#include <gtk/gtk.h>
#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <sstream>
#include <string>
#include <sys/stat.h>
#include <thread>
#ifdef _WIN32
#include <io.h>
#include <shellapi.h>
#include <windows.h>
#include <direct.h>
#else
#include <dirent.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/un.h>
#include <unistd.h>
#endif
#include <vector>

namespace {

const char* kBase = "https://saimotv.com";
const char* kUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/120.0 Safari/537.36";
const int kCardImageW = 200;
const int kCardImageH = 300;
const int kActorCheckLimit = 30;

// ---------- small text helpers ----------

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
}

std::string stripAccents(const std::string& s) {
    static const struct {
        const char* from;
        const char* to;
    } map[] = {
        {"á", "a"}, {"à", "a"}, {"â", "a"}, {"ã", "a"}, {"ä", "a"},
        {"é", "e"}, {"è", "e"}, {"ê", "e"}, {"ë", "e"}, {"í", "i"},
        {"ì", "i"}, {"î", "i"}, {"ï", "i"}, {"ó", "o"}, {"ò", "o"},
        {"ô", "o"}, {"õ", "o"}, {"ö", "o"}, {"ú", "u"}, {"ù", "u"},
        {"û", "u"}, {"ü", "u"}, {"ç", "c"}, {"ñ", "n"},
        {"Á", "A"}, {"À", "A"}, {"Â", "A"}, {"Ã", "A"}, {"Ä", "A"},
        {"É", "E"}, {"È", "E"}, {"Ê", "E"}, {"Ë", "E"}, {"Í", "I"},
        {"Ì", "I"}, {"Î", "I"}, {"Ï", "I"}, {"Ó", "O"}, {"Ò", "O"},
        {"Ô", "O"}, {"Õ", "O"}, {"Ö", "O"}, {"Ú", "U"}, {"Ù", "U"},
        {"Û", "U"}, {"Ü", "U"}, {"Ç", "C"}, {"Ñ", "N"},
    };
    std::string out;
    for (size_t i = 0; i < s.size();) {
        bool matched = false;
        for (const auto& e : map) {
            size_t len = std::char_traits<char>::length(e.from);
            if (s.compare(i, len, e.from) == 0) {
                out += e.to;
                i += len;
                matched = true;
                break;
            }
        }
        if (!matched) out += s[i++];
    }
    return out;
}

std::string normalizeForSearch(const std::string& s) { return toLower(stripAccents(trim(s))); }

std::string decodeEntities(const std::string& s) {
    std::string out;
    out.reserve(s.size());
    for (size_t i = 0; i < s.size(); ++i) {
        if (s[i] != '&') {
            out += s[i];
            continue;
        }
        size_t semi = s.find(';', i);
        if (semi == std::string::npos || semi - i > 10) {
            out += s[i];
            continue;
        }
        std::string ent = s.substr(i + 1, semi - i - 1);
        if (ent == "amp") out += '&';
        else if (ent == "quot") out += '"';
        else if (ent == "apos" || ent == "#39") out += '\'';
        else if (ent == "lt") out += '<';
        else if (ent == "gt") out += '>';
        else if (ent == "nbsp") out += ' ';
        else if (!ent.empty() && ent[0] == '#') {
            long code = 0;
            if (ent.size() > 1 && (ent[1] == 'x' || ent[1] == 'X'))
                code = std::strtol(ent.c_str() + 2, nullptr, 16);
            else
                code = std::strtol(ent.c_str() + 1, nullptr, 10);
            if (code > 0 && code < 128) out += static_cast<char>(code);
            else if (code > 0) out += '?';
            else out += s.substr(i, semi - i + 1);
        } else {
            out += s.substr(i, semi - i + 1);
        }
        i = semi;
    }
    return out;
}

std::string stripTags(const std::string& s) {
    std::string out;
    bool inTag = false;
    for (char c : s) {
        if (c == '<') inTag = true;
        else if (c == '>') inTag = false;
        else if (!inTag) out += c;
    }
    return trim(decodeEntities(out));
}

std::string escapeMarkup(const std::string& s) {
    std::string out;
    for (char c : s) {
        if (c == '&') out += "&amp;";
        else if (c == '<') out += "&lt;";
        else if (c == '>') out += "&gt;";
        else out += c;
    }
    return out;
}

std::string findAttr(const std::string& block, const std::string& attr) {
    std::string key = attr + "=\"";
    size_t p = block.find(key);
    if (p == std::string::npos) return "";
    p += key.size();
    size_t e = block.find('"', p);
    if (e == std::string::npos) return "";
    return block.substr(p, e - p);
}

std::string findElementText(const std::string& block, const std::string& cls) {
    std::string key = "class=\"" + cls + "\"";
    size_t p = block.find(key);
    if (p == std::string::npos) return "";
    size_t open = block.find('>', p);
    if (open == std::string::npos) return "";
    std::string tag;
    for (size_t i = p + 1; i-- > 0;) {
        if (block[i] == '<') {
            size_t j = i + 1;
            while (j < block.size() &&
                   (std::isalnum(static_cast<unsigned char>(block[j])) || block[j] == '-'))
                ++j;
            tag = block.substr(i + 1, j - i - 1);
            break;
        }
        if (i == 0) break;
    }
    if (tag.empty()) return "";
    size_t close = block.find("</" + tag + ">", open);
    if (close == std::string::npos) return "";
    return trim(stripTags(block.substr(open + 1, close - open - 1)));
}

std::string sanitizeFileName(std::string s) {
    for (char& c : s) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' || c == '<' ||
            c == '>' || c == '|' || c == '\n' || c == '\r' || c == '\t')
            c = '_';
    }
    s = trim(s);
    if (s.empty()) s = "video";
    return s;
}

std::string dirName(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    if (p == std::string::npos) return ".";
    if (p == 0) return "/";
    return path.substr(0, p);
}

std::string baseName(const std::string& path) {
    size_t p = path.find_last_of("/\\");
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string stripExtension(const std::string& name) {
    size_t p = name.find_last_of('.');
    size_t slash = name.find_last_of("/\\");
    if (p == std::string::npos || (slash != std::string::npos && p < slash)) return name;
    return name.substr(0, p);
}

std::string joinPath(const std::string& left, const std::string& right) {
    if (left.empty()) return right;
    char last = left.back();
    if (last == '/' || last == '\\') return left + right;
    return left + "/" + right;
}

std::string extractYear(const std::string& text) {
    for (size_t i = 0; i + 4 <= text.size(); ++i) {
        bool digits = true;
        for (size_t k = 0; k < 4; ++k)
            if (!std::isdigit(static_cast<unsigned char>(text[i + k]))) digits = false;
        if (digits) return text.substr(i, 4);
    }
    return "";
}

bool parseYearValue(const std::string& text, int& year) {
    std::string t = trim(text);
    if (t.size() != 4) return false;
    for (char c : t)
        if (!std::isdigit(static_cast<unsigned char>(c))) return false;
    year = std::atoi(t.c_str());
    return true;
}

// Accepta "2024" (exato) ou faixa "2020-2024" / "2020..2024".
bool yearMatchesFilter(const std::string& metaYear, const std::string& yearFilter) {
    int itemYear = 0;
    if (!parseYearValue(metaYear, itemYear)) return false;
    std::string f = trim(yearFilter);
    size_t sep = f.find("..");
    size_t sepLen = 2;
    if (sep == std::string::npos) {
        sep = f.find('-', 4);
        sepLen = 1;
    }
    if (sep != std::string::npos) {
        int low = 0, high = 0;
        if (parseYearValue(f.substr(0, sep), low) && parseYearValue(f.substr(sep + sepLen), high))
            return itemYear >= low && itemYear <= high;
        return false;
    }
    int wanted = 0;
    return parseYearValue(f, wanted) && itemYear == wanted;
}

std::vector<std::string> splitByComma(const std::string& text) {
    std::vector<std::string> out;
    std::string cur;
    for (char c : text) {
        if (c == ',') {
            cur = trim(cur);
            if (!cur.empty()) out.push_back(cur);
            cur.clear();
        } else {
            cur += c;
        }
    }
    cur = trim(cur);
    if (!cur.empty()) out.push_back(cur);
    return out;
}

std::string jsonEscape(const std::string& s) {
    std::string out;
    char buf[8];
    for (unsigned char c : s) {
        if (c == '"') out += "\\\"";
        else if (c == '\\') out += "\\\\";
        else if (c == '\n') out += "\\n";
        else if (c == '\r') out += "\\r";
        else if (c == '\t') out += "\\t";
        else if (c < 0x20) {
            std::snprintf(buf, sizeof(buf), "\\u%04x", c);
            out += buf;
        } else {
            out += static_cast<char>(c);
        }
    }
    return out;
}

std::string jsonString(const std::string& s) { return "\"" + jsonEscape(s) + "\""; }

std::string jsonStringArray(const std::vector<std::string>& values) {
    std::string out = "[";
    for (size_t i = 0; i < values.size(); ++i) {
        if (i) out += ", ";
        out += jsonString(values[i]);
    }
    out += "]";
    return out;
}

// ---------- filesystem / settings ----------

bool makeDirs(const std::string& path) {
    if (path.empty()) return false;
    for (size_t i = 1; i <= path.size(); ++i) {
        if (i == path.size() || path[i] == '/' || path[i] == '\\') {
            std::string segment = path.substr(0, i);
            if (segment.empty() || segment == "/" || segment == "\\") continue;
            struct stat st;
            if (stat(segment.c_str(), &st) == 0) continue;
#ifdef _WIN32
            _mkdir(segment.c_str());
#else
            mkdir(segment.c_str(), 0777);
#endif
        }
    }
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

std::string homeDirectory() {
    const char* home = std::getenv("HOME");
    if (!home || !*home) home = std::getenv("USERPROFILE");
    return home ? home : ".";
}

std::string defaultDownloadFolder() { return joinPath(homeDirectory(), "Downloads"); }

std::string configFilePath() {
#ifdef _WIN32
    const char* appData = std::getenv("APPDATA");
    std::string root = appData && *appData ? appData : homeDirectory();
#else
    const char* xdg = std::getenv("XDG_CONFIG_HOME");
    std::string root = xdg && *xdg ? xdg : joinPath(homeDirectory(), ".config");
#endif
    return joinPath(joinPath(root, "saimotv-downloader"), "config.txt");
}

struct Settings {
    std::string downloadFolder;
    bool createSubfolders = false;
    std::string accentColor = "#E50914";
};

bool readWholeFile(const std::string& path, std::string& out) {
    FILE* f = std::fopen(path.c_str(), "rb");
    if (!f) return false;
    char buffer[8192];
    size_t readCount = 0;
    out.clear();
    while ((readCount = std::fread(buffer, 1, sizeof(buffer), f)) > 0) out.append(buffer, readCount);
    std::fclose(f);
    return true;
}

bool writeWholeFile(const std::string& path, const std::string& content) {
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    size_t written = std::fwrite(content.data(), 1, content.size(), f);
    std::fclose(f);
    return written == content.size();
}

Settings loadSettings() {
    Settings settings;
    settings.downloadFolder = defaultDownloadFolder();
    std::string content;
    if (!readWholeFile(configFilePath(), content)) return settings;
    std::istringstream input(content);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        size_t equalPos = line.find('=');
        if (equalPos == std::string::npos) continue;
        std::string key = trim(line.substr(0, equalPos));
        std::string value = trim(line.substr(equalPos + 1));
        if (key == "download_folder" && !value.empty())
            settings.downloadFolder = value;
        else if (key == "create_subfolders")
            settings.createSubfolders = value == "1" || toLower(value) == "true";
        else if (key == "accent_color" && value.size() == 7 && value[0] == '#' &&
                 std::all_of(value.begin() + 1, value.end(),
                             [](char c) { return std::isxdigit(static_cast<unsigned char>(c)); }))
            settings.accentColor = value;
    }
    return settings;
}

bool saveSettings(const Settings& settings) {
    std::string path = configFilePath();
    makeDirs(dirName(path));
    std::string content = "download_folder=" + settings.downloadFolder + "\n" +
                          std::string("create_subfolders=") + (settings.createSubfolders ? "1\n" : "0\n") +
                          "accent_color=" + settings.accentColor + "\n";
    return writeWholeFile(path, content);
}

long long fileSizeOf(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? static_cast<long long>(st.st_size) : -1;
}

bool pathIsDirectory(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode);
}

bool listDirectoryEntries(const std::string& dir, std::vector<std::string>& names) {
    names.clear();
#ifdef _WIN32
    std::string pattern = joinPath(dir, "*");
    WIN32_FIND_DATAA findData;
    HANDLE handle = FindFirstFileA(pattern.c_str(), &findData);
    if (handle == INVALID_HANDLE_VALUE) return false;
    do {
        std::string name = findData.cFileName;
        if (name != "." && name != "..") names.push_back(name);
    } while (FindNextFileA(handle, &findData) != 0);
    FindClose(handle);
    return true;
#else
    DIR* handle = opendir(dir.c_str());
    if (!handle) return false;
    struct dirent* entry = nullptr;
    while ((entry = readdir(handle)) != nullptr) {
        std::string name = entry->d_name;
        if (name != "." && name != "..") names.push_back(name);
    }
    closedir(handle);
    return true;
#endif
}

// ---------- domain types ----------

struct Item {
    std::string title;
    std::string meta;
    std::string type;
    std::string url;
    std::string poster;
};

struct Episode {
    int season = 0;
    int number = 0;
    std::string version;
    std::string label;
    std::string url;
};

struct GenreOption {
    std::string slug;
    std::string label;
};

struct DetailMetadata {
    std::string title;
    std::string metaRaw;
    std::string year;
    std::string synopsis;
    std::string castText;
    std::string directorText;
    std::string posterUrl;
    std::vector<std::string> genres;
};

enum class TaskKind { None, List, Series, Download, Genres };

struct Task {
    std::mutex m;
    TaskKind kind = TaskKind::None;
    bool active = false;
    bool done = false;
    bool ok = false;
    double progress = -1.0;
    std::string status;
    std::string info;
    std::string message;
    std::string speedText;
    std::string downloadingUrl;
    std::string poster;
    std::string detailTitle;
    std::string detailMeta;
    DetailMetadata metadata;
    std::vector<Item> items;
    std::vector<Episode> episodes;
    std::vector<GenreOption> genreOptions;
    std::vector<std::pair<std::string, std::string>> castPhotos;

    void reset() {
        kind = TaskKind::None;
        active = true;
        done = false;
        ok = false;
        progress = -1.0;
        status.clear();
        info.clear();
        message.clear();
        speedText.clear();
        downloadingUrl.clear();
        poster.clear();
        detailTitle.clear();
        detailMeta.clear();
        metadata = DetailMetadata{};
        items.clear();
        episodes.clear();
        genreOptions.clear();
        castPhotos.clear();
    }
};

// ---------- HTTP ----------

const std::string& caBundlePath() {
    static const std::string path = []() -> std::string {
#ifdef _WIN32
        char exe[MAX_PATH];
        DWORD n = GetModuleFileNameA(nullptr, exe, MAX_PATH);
        if (n > 0 && n < MAX_PATH) {
            std::string full(exe, n);
            size_t slash = full.find_last_of("\\/");
            if (slash != std::string::npos) {
                std::string candidate = full.substr(0, slash) + "\\etc\\ssl\\certs\\ca-bundle.crt";
                struct stat st;
                if (stat(candidate.c_str(), &st) == 0) return candidate;
            }
        }
        (void)n;
#endif
        return "";
    }();
    return path;
}

size_t writeStringCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    auto* out = static_cast<std::string*>(userdata);
    out->append(ptr, size * nmemb);
    return size * nmemb;
}

bool httpGet(const std::string& url, std::string& out, std::string& err) {
    CURL* curl = curl_easy_init();
    if (!curl) {
        err = "Falha ao iniciar libcurl";
        return false;
    }
    out.clear();
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeStringCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, &out);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 15L);
    curl_easy_setopt(curl, CURLOPT_TIMEOUT, 40L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    if (!caBundlePath().empty()) curl_easy_setopt(curl, CURLOPT_CAINFO, caBundlePath().c_str());
    CURLcode rc = curl_easy_perform(curl);
    long code = 0;
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &code);
    curl_easy_cleanup(curl);
    if (rc != CURLE_OK) {
        err = curl_easy_strerror(rc);
        return false;
    }
    if (code >= 400) {
        err = "HTTP " + std::to_string(code);
        return false;
    }
    return true;
}

bool truncateFile(const std::string& path, long long size) {
    FILE* f = std::fopen(path.c_str(), "r+b");
    if (!f) return false;
#ifdef _WIN32
    bool ok = _chsize_s(_fileno(f), size) == 0;
#else
    bool ok = ::ftruncate(fileno(f), static_cast<off_t>(size)) == 0;
#endif
    std::fclose(f);
    return ok;
}

std::string formatSize(double bytes) {
    char buf[64];
    if (bytes >= 1024.0 * 1024.0 * 1024.0)
        std::snprintf(buf, sizeof(buf), "%.2f GB", bytes / (1024.0 * 1024.0 * 1024.0));
    else if (bytes >= 1024.0 * 1024.0)
        std::snprintf(buf, sizeof(buf), "%.1f MB", bytes / (1024.0 * 1024.0));
    else
        std::snprintf(buf, sizeof(buf), "%.0f KB", bytes / 1024.0);
    return buf;
}

std::string formatDuration(long long seconds) {
    if (seconds < 60) return std::to_string(seconds) + "s";
    long long m = seconds / 60;
    if (m < 60) return std::to_string(m) + "m " + std::to_string(seconds % 60) + "s";
    return std::to_string(m / 60) + "h " + std::to_string(m % 60) + "m";
}

struct DownloadCtx {
    Task* task = nullptr;
    CURL* curl = nullptr;
    long long offset = 0;
    std::string fileName;
    std::string folder;
    std::string source;
    std::string prefix;
};

int downloadProgressCb(void* p, curl_off_t dltotal, curl_off_t dlnow, curl_off_t, curl_off_t) {
    auto* ctx = static_cast<DownloadCtx*>(p);
    double now = static_cast<double>(ctx->offset) + static_cast<double>(dlnow);
    double total = dltotal > 0 ? static_cast<double>(ctx->offset) + static_cast<double>(dltotal) : 0.0;
    curl_off_t speed = 0;
    curl_easy_getinfo(ctx->curl, CURLINFO_SPEED_DOWNLOAD_T, &speed);
    std::string line = "Baixando... " + formatSize(now);
    if (total > 0) {
        int pct = static_cast<int>(now * 100.0 / total);
        if (pct > 100) pct = 100;
        line += " / " + formatSize(total) + " (" + std::to_string(pct) + "%)";
    }
    if (speed > 0) {
        line += " · " + formatSize(static_cast<double>(speed)) + "/s";
        if (total > now) {
            line += " · faltam " +
                    formatDuration(static_cast<long long>((total - now) / static_cast<double>(speed)));
        }
    }
    std::string prefixText = ctx->prefix.empty() ? "" : ctx->prefix + "\n";
    std::lock_guard<std::mutex> lock(ctx->task->m);
    if (total > 0) ctx->task->progress = now / total;
    ctx->task->speedText = speed > 0 ? formatSize(static_cast<double>(speed)) + "/s" : "";
    ctx->task->status = ctx->prefix.empty() ? "Baixando..." : ctx->prefix;
    ctx->task->info = prefixText + "Arquivo: " + ctx->fileName + "\nPasta: " + ctx->folder + "\n" +
                      line + " · " + ctx->source;
    return 0;
}

size_t writeFileCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    return std::fwrite(ptr, size, nmemb, static_cast<FILE*>(userdata)) * size;
}

bool tryDownloadOnce(const std::string& url, const std::string& path, long long offset, Task& task,
                     const std::string& sourceLabel, const std::string& prefix, std::string& err,
                     long& httpCode) {
    httpCode = 0;
    FILE* f = std::fopen(path.c_str(), offset > 0 ? "ab" : "wb");
    if (!f) {
        err = "Não foi possível criar o arquivo";
        return false;
    }
    CURL* curl = curl_easy_init();
    if (!curl) {
        std::fclose(f);
        err = "Falha ao iniciar libcurl";
        return false;
    }
    DownloadCtx ctx;
    ctx.task = &task;
    ctx.curl = curl;
    ctx.offset = offset;
    ctx.fileName = baseName(path);
    if (ctx.fileName.size() > 5 && ctx.fileName.compare(ctx.fileName.size() - 5, 5, ".part") == 0)
        ctx.fileName.resize(ctx.fileName.size() - 5);
    ctx.folder = dirName(path);
    ctx.source = sourceLabel;
    ctx.prefix = prefix;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
    if (offset > 0) curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(offset));
    curl_easy_setopt(curl, CURLOPT_WRITEFUNCTION, writeFileCb);
    curl_easy_setopt(curl, CURLOPT_WRITEDATA, f);
    curl_easy_setopt(curl, CURLOPT_CONNECTTIMEOUT, 20L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_LIMIT, 1024L);
    curl_easy_setopt(curl, CURLOPT_LOW_SPEED_TIME, 30L);
    curl_easy_setopt(curl, CURLOPT_NOSIGNAL, 1L);
    curl_easy_setopt(curl, CURLOPT_NOPROGRESS, 0L);
    curl_easy_setopt(curl, CURLOPT_XFERINFOFUNCTION, downloadProgressCb);
    curl_easy_setopt(curl, CURLOPT_XFERINFODATA, &ctx);
    curl_easy_setopt(curl, CURLOPT_ACCEPT_ENCODING, "");
    if (!caBundlePath().empty()) curl_easy_setopt(curl, CURLOPT_CAINFO, caBundlePath().c_str());
    CURLcode rc = curl_easy_perform(curl);
    curl_easy_getinfo(curl, CURLINFO_RESPONSE_CODE, &httpCode);
    curl_easy_cleanup(curl);
    std::fclose(f);
    if (rc != CURLE_OK) {
        err = curl_easy_strerror(rc);
        return false;
    }
    if (httpCode >= 400) {
        err = "HTTP " + std::to_string(httpCode);
        return false;
    }
    return true;
}

bool httpDownload(const std::string& url, const std::string& path, Task& task,
                  const std::string& sourceLabel, const std::string& prefix, std::string& err) {
    long long existing = fileSizeOf(path);
    if (existing < 0) existing = 0;
    long code = 0;
    if (tryDownloadOnce(url, path, existing, task, sourceLabel, prefix, err, code)) return true;
    if (existing > 0) {
        if (code == 416) return true;
        if (code == 200) {
            {
                std::lock_guard<std::mutex> lock(task.m);
                task.progress = 0.0;
            }
            bool ok = tryDownloadOnce(url, path, 0, task, sourceLabel, prefix, err, code);
            return ok && code < 400;
        }
        if (code >= 400) {
            if (!truncateFile(path, existing)) std::remove(path.c_str());
        }
    } else if (code >= 400) {
        std::remove(path.c_str());
    }
    return false;
}

// ---------- HTML parsing ----------

std::vector<Item> parseCards(const std::string& html) {
    std::vector<Item> out;
    std::set<std::string> seen;
    size_t pos = 0;
    while (true) {
        size_t start = html.find("<a class=\"poster-card", pos);
        if (start == std::string::npos) break;
        size_t end = html.find("</a>", start);
        if (end == std::string::npos) break;
        std::string block = html.substr(start, end - start + 4);
        pos = end + 4;
        std::string href = findAttr(block, "href");
        if (href.empty() || !seen.insert(href).second) continue;
        Item it;
        it.url = kBase + href;
        size_t imgPos = block.find("<img");
        if (imgPos != std::string::npos) it.poster = findAttr(block.substr(imgPos, 400), "src");
        it.title = findElementText(block, "poster-title");
        it.meta = findElementText(block, "poster-meta");
        it.type = href.rfind("/serie/", 0) == 0 ? "Série" : "Filme";
        if (it.title.empty()) continue;
        out.push_back(it);
    }
    return out;
}

std::string extractPoster(const std::string& html) {
    size_t p = html.find("detail-poster");
    if (p != std::string::npos) {
        size_t img = html.find("<img", p);
        if (img != std::string::npos && img - p < 600) {
            std::string src = findAttr(html.substr(img, 500), "src");
            if (src.rfind("http", 0) == 0) return src;
        }
    }
    size_t og = html.find("property=\"og:image\"");
    if (og != std::string::npos) {
        size_t tag = html.rfind("<meta", og);
        if (tag != std::string::npos) {
            std::string content = findAttr(html.substr(tag, 600), "content");
            if (content.rfind("http", 0) == 0) return content;
        }
    }
    return "";
}

std::vector<Episode> parseEpisodes(const std::string& html, const std::string& serieHref) {
    std::vector<Episode> out;
    std::set<std::string> seen;
    size_t pos = 0;
    std::string needle = "class=\"ep\" href=\"" + serieHref + "/temporada-";
    while (true) {
        size_t p = html.find(needle, pos);
        if (p == std::string::npos) break;
        size_t q1 = html.find("\"", html.find("href=", p)) + 1;
        size_t q2 = html.find('"', q1);
        if (q2 == std::string::npos) break;
        std::string href = html.substr(q1, q2 - q1);
        pos = q2 + 1;
        if (!seen.insert(href).second) continue;
        size_t tpos = href.find("/temporada-");
        size_t epos = href.find("/episodio-");
        if (tpos == std::string::npos || epos == std::string::npos) continue;
        Episode ep;
        ep.season = std::atoi(href.substr(tpos + 11, epos - tpos - 11).c_str());
        ep.number = std::atoi(href.substr(epos + 10).c_str());
        ep.url = kBase + href;
        size_t verPos = html.find("class=\"ep-ver\"", q2);
        if (verPos != std::string::npos && verPos - q2 < 400) {
            size_t open = html.find('>', verPos);
            size_t close = html.find("</span>", open);
            if (open != std::string::npos && close != std::string::npos)
                ep.version = trim(stripTags(html.substr(open + 1, close - open - 1)));
        }
        ep.label = "Episódio " + std::to_string(ep.number);
        if (!ep.version.empty()) ep.label += " (" + ep.version + ")";
        out.push_back(ep);
    }
    return out;
}

std::vector<std::string> extractMp4(const std::string& html) {
    std::vector<std::string> out;
    std::set<std::string> seen;
    size_t pos = 0;
    while (true) {
        size_t p = html.find("http", pos);
        if (p == std::string::npos) break;
        size_t e = p;
        while (e < html.size()) {
            unsigned char c = static_cast<unsigned char>(html[e]);
            if (c == '"' || c == '\'' || c == '<' || c == '>' || c == '\\' || std::isspace(c) ||
                c == ')' || c == '(')
                break;
            ++e;
        }
        std::string url = html.substr(p, e - p);
        pos = e > p ? e : p + 4;
        if (url.find(".mp4") == std::string::npos) continue;
        while (!url.empty() && (url.back() == '.' || url.back() == ',' || url.back() == ';'))
            url.pop_back();
        if (seen.insert(url).second) out.push_back(url);
    }
    return out;
}

std::string prettifySlug(std::string slug) {
    if (slug.size() > 5 && slug[slug.size() - 5] == '-' &&
        std::all_of(slug.end() - 4, slug.end(),
                    [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }))
        slug.resize(slug.size() - 5);
    for (char& c : slug) {
        if (c == '-') c = ' ';
    }
    if (!slug.empty()) slug[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(slug[0])));
    return slug;
}

std::string lastPathSegment(const std::string& url) {
    size_t schemeEnd = url.find("://");
    size_t searchFrom = schemeEnd == std::string::npos ? 0 : schemeEnd + 3;
    size_t p = url.find('/', searchFrom);
    if (p == std::string::npos) return "";
    return url.substr(p);
}

// Extrai sinopse, gêneros, elenco, direção e ano do que a página de detalhe expõe.
DetailMetadata parseDetailMetadata(const std::string& html, const std::string& titleFallback) {
    DetailMetadata meta;
    meta.title = findElementText(html, "page-title");
    if (meta.title.empty()) meta.title = titleFallback;
    meta.metaRaw = findElementText(html, "detail-meta");
    meta.year = extractYear(meta.metaRaw);
    if (meta.year.empty()) meta.year = extractYear(meta.title);
    meta.posterUrl = extractPoster(html);

    size_t synopsisPos = html.find("class=\"detail-text\"");
    if (synopsisPos != std::string::npos) {
        size_t open = html.find('>', synopsisPos);
        size_t close = open == std::string::npos ? std::string::npos : html.find("</p>", open);
        if (close != std::string::npos) meta.synopsis = stripTags(html.substr(open + 1, close - open - 1));
    }

    size_t pos = 0;
    while (true) {
        size_t p = html.find("class=\"tag\" href=\"", pos);
        if (p == std::string::npos) break;
        std::string href = findAttr(html.substr(p, 300), "href");
        size_t open = html.find('>', p);
        size_t close = open == std::string::npos ? std::string::npos : html.find("</a>", open);
        if (close == std::string::npos) break;
        pos = close + 4;
        if (href.find("/genero/") == std::string::npos) continue;
        std::string label = stripTags(html.substr(open + 1, close - open - 1));
        if (!label.empty() && std::find(meta.genres.begin(), meta.genres.end(), label) == meta.genres.end())
            meta.genres.push_back(label);
    }

    auto creditValue = [&](const std::string& term) -> std::string {
        std::string needle = "<dt>" + term + "</dt>";
        size_t p = html.find(needle);
        if (p == std::string::npos) return "";
        size_t ddOpen = html.find("<dd>", p + needle.size());
        if (ddOpen == std::string::npos) return "";
        size_t contentStart = ddOpen + 4;
        size_t ddClose = html.find("</dd>", contentStart);
        if (ddClose == std::string::npos) return "";
        return stripTags(html.substr(contentStart, ddClose - contentStart));
    };
    meta.castText = creditValue("Elenco");
    meta.directorText = creditValue("Direção");
    return meta;
}

// href="/filmes/genero/<slug>">Ação</a> -> slug + rótulo, na ordem da página.
std::vector<GenreOption> parseGenreLinks(const std::string& html, const std::string& hrefPrefix) {
    std::vector<GenreOption> out;
    std::set<std::string> seen;
    size_t pos = 0;
    std::string needle = "href=\"" + hrefPrefix;
    while (true) {
        size_t p = html.find(needle, pos);
        if (p == std::string::npos) break;
        size_t slugStart = p + needle.size();
        size_t slugEnd = html.find('"', slugStart);
        if (slugEnd == std::string::npos) break;
        std::string slug = html.substr(slugStart, slugEnd - slugStart);
        size_t open = html.find('>', slugEnd);
        size_t close = open == std::string::npos ? std::string::npos : html.find("</a>", open);
        if (close == std::string::npos) break;
        pos = close + 4;
        if (slug.empty() || !seen.insert(slug).second) continue;
        GenreOption option;
        option.slug = slug;
        option.label = stripTags(html.substr(open + 1, close - open - 1));
        if (option.label.empty()) option.label = prettifySlug(slug);
        out.push_back(option);
    }
    return out;
}

// ---------- info.json ----------

bool writeInfoJson(const std::string& directory, const std::string& typeLabel,
                   const DetailMetadata& metadata, const std::string& pageUrl,
                   const std::string& posterUrl, const std::vector<Episode>& episodes) {
    if (directory.empty()) return false;
    makeDirs(directory);
    std::string title = metadata.title;
    std::string content = "{\n";
    content += "  \"tipo\": " + jsonString(typeLabel) + ",\n";
    content += "  \"titulo\": " + jsonString(title) + ",\n";
    content += "  \"meta\": " + jsonString(metadata.metaRaw) + ",\n";
    int year = 0;
    if (parseYearValue(metadata.year, year)) content += "  \"ano\": " + std::to_string(year) + ",\n";
    content += "  \"generos\": " + jsonStringArray(metadata.genres) + ",\n";
    content += "  \"elenco\": " + jsonStringArray(splitByComma(metadata.castText)) + ",\n";
    if (!metadata.directorText.empty())
        content += "  \"direcao\": " + jsonString(metadata.directorText) + ",\n";
    content += "  \"sinopse\": " + jsonString(metadata.synopsis) + ",\n";
    content += "  \"url\": " + jsonString(pageUrl) + ",\n";
    content += "  \"poster_url\": " + jsonString(posterUrl) + ",\n";
    if (!episodes.empty()) {
        std::map<int, std::vector<Episode>> bySeason;
        for (const Episode& ep : episodes) bySeason[ep.season].push_back(ep);
        content += "  \"temporadas\": [\n";
        bool firstSeason = true;
        for (const auto& seasonPair : bySeason) {
            if (!firstSeason) content += ",\n";
            firstSeason = false;
            content += "    {\"numero\": " + std::to_string(seasonPair.first) + ", \"episodios\": [";
            bool firstEpisode = true;
            for (const Episode& ep : seasonPair.second) {
                if (!firstEpisode) content += ", ";
                firstEpisode = false;
                content += "{\"numero\": " + std::to_string(ep.number) + ", \"versao\": " +
                           jsonString(ep.version) + ", \"url\": " + jsonString(ep.url) + "}";
            }
            content += "]}";
        }
        content += "\n  ]\n";
    } else {
        content += "  \"temporadas\": []\n";
    }
    content += "}\n";
    return writeWholeFile(joinPath(directory, "info.json"), content);
}

// ---------- download workers ----------

bool savePosterFile(const std::string& url, const std::string& path) {
    std::string data, err;
    if (!httpGet(url, data, err) || data.empty()) return false;
    return writeWholeFile(path, data);
}

// Baixa um MP4 (com retomada .part e fallback entre fontes). detailHtmlOut recebe
// a página usada para reutilizar metadados/pôster sem baixar de novo.
bool downloadOneMp4(Task& task, const std::string& detailUrl, const std::string& outPath,
                    const std::string& prefix, std::string& detailHtmlOut, std::string& errOut) {
    makeDirs(dirName(outPath));
    const std::string fileLabel =
        "Arquivo: " + baseName(outPath) + "\nPasta: " + dirName(outPath) + "\n";
    const std::string prefixText = prefix.empty() ? "" : prefix + "\n";
    {
        std::lock_guard<std::mutex> lock(task.m);
        task.status = prefix.empty() ? "Buscando link do vídeo..." : prefix;
        task.info = prefixText + fileLabel + "Buscando link do vídeo...";
        task.progress = -1.0;
    }
    std::string html, err;
    if (!httpGet(detailUrl, html, err)) {
        errOut = "Erro ao abrir a página: " + err;
        std::lock_guard<std::mutex> lock(task.m);
        task.message = errOut;
        task.info = prefixText + fileLabel + errOut;
        return false;
    }
    detailHtmlOut = html;
    std::vector<std::string> links = extractMp4(html);
    if (links.empty()) {
        errOut = "Nenhum link MP4 encontrado nesta página.";
        std::lock_guard<std::mutex> lock(task.m);
        task.message = errOut;
        task.info = prefixText + fileLabel + "Nenhum link MP4 encontrado.";
        return false;
    }
    std::string tmp = outPath + ".part";
    std::string lastErr = "nenhuma fonte disponível";
    bool downloaded = false;
    for (size_t i = 0; i < links.size() && !downloaded; ++i) {
        std::string sourceLabel = links.size() > 1
                                      ? "fonte " + std::to_string(i + 1) + "/" + std::to_string(links.size())
                                      : "fonte única";
        for (int attempt = 0; attempt < 2; ++attempt) {
            long long have = fileSizeOf(tmp);
            if (have < 0) have = 0;
            {
                std::lock_guard<std::mutex> lock(task.m);
                task.status = prefix.empty() ? "Baixando..." : prefix;
                task.progress = -1.0;
                task.info = prefixText + fileLabel +
                            (have > 0
                                 ? "Retomando de " + formatSize(static_cast<double>(have)) + " · "
                                 : "") +
                            sourceLabel;
            }
            if (httpDownload(links[i], tmp, task, sourceLabel, prefix, err)) {
                if (std::rename(tmp.c_str(), outPath.c_str()) != 0) {
                    std::remove(tmp.c_str());
                    errOut = "Erro ao salvar o arquivo.";
                    std::lock_guard<std::mutex> lock(task.m);
                    task.info = prefixText + fileLabel + errOut;
                    return false;
                }
                downloaded = true;
                break;
            }
            lastErr = err;
            long long after = fileSizeOf(tmp);
            if (after < 0) after = 0;
            bool permanent = err.rfind("HTTP 4", 0) == 0;
            if (permanent || after <= have) break;
        }
    }
    if (!downloaded) {
        long long partial = fileSizeOf(tmp);
        if (partial < 0) partial = 0;
        errOut = partial > 0 ? "Download interrompido (" + lastErr + "). " +
                                   formatSize(static_cast<double>(partial)) +
                                   " salvos; clique em Baixar para retomar."
                             : "Erro no download (" + lastErr +
                                   "). Verifique se o vídeo ainda está disponível no site.";
        std::lock_guard<std::mutex> lock(task.m);
        task.info = prefixText + fileLabel + "Interrompido (" + lastErr + ")" +
                    (partial > 0 ? " · parcial de " + formatSize(static_cast<double>(partial)) +
                                       " mantido para retomada"
                                 : "");
        return false;
    }
    return true;
}

void finishWithPosterAndInfo(const std::string& posterUrl, const std::string& posterPath,
                             const std::string& infoDirectory, const std::string& typeLabel,
                             const DetailMetadata& metadata, const std::string& pageUrl,
                             const std::vector<Episode>& episodes, bool& posterSaved) {
    if (!posterUrl.empty() && !posterSaved) {
        if (savePosterFile(posterUrl, posterPath)) posterSaved = true;
    }
    writeInfoJson(infoDirectory, typeLabel, metadata, pageUrl, posterUrl, episodes);
}

void runFilmDownload(Task& task, const Item& item, const std::string& outPath) {
    std::string html, err;
    if (!downloadOneMp4(task, item.url, outPath, "", html, err)) {
        std::lock_guard<std::mutex> lock(task.m);
        task.message = err;
        return;
    }
    DetailMetadata metadata = parseDetailMetadata(html, item.title);
    std::string posterUrl = !item.poster.empty() ? item.poster : metadata.posterUrl;
    std::string posterPath = joinPath(dirName(outPath), sanitizeFileName(item.title) + "-poster.jpg");
    bool posterSaved = false;
    finishWithPosterAndInfo(posterUrl, posterPath, dirName(outPath), "Filme", metadata, item.url, {},
                            posterSaved);
    std::string fileLabel = "Arquivo: " + baseName(outPath) + "\nPasta: " + dirName(outPath) + "\n";
    std::lock_guard<std::mutex> lock(task.m);
    task.ok = true;
    task.progress = 1.0;
    task.status = "Concluído";
    task.message = "Salvo em " + outPath + (posterSaved ? " (+ pôster)" : "");
    task.info = fileLabel + "Concluído" + (posterSaved ? " · pôster: " + baseName(posterPath) : " (sem pôster)");
}

void runEpisodeDownload(Task& task, const std::string& seriesTitle, const std::string& seriesUrl,
                        const Episode& episode, const std::string& outPath,
                        const std::string& infoDirectory, DetailMetadata metadata,
                        const std::vector<Episode>& allEpisodes, const std::string& posterHint) {
    std::string html, err;
    if (!downloadOneMp4(task, episode.url, outPath, "", html, err)) {
        std::lock_guard<std::mutex> lock(task.m);
        task.message = err;
        return;
    }
    if (metadata.title.empty() && !seriesUrl.empty()) {
        std::string seriesHtml, seriesErr;
        if (httpGet(seriesUrl, seriesHtml, seriesErr)) metadata = parseDetailMetadata(seriesHtml, seriesTitle);
    }
    if (metadata.title.empty()) metadata.title = seriesTitle;
    std::string posterUrl = !posterHint.empty() ? posterHint : metadata.posterUrl;
    std::string posterPath = joinPath(dirName(outPath), sanitizeFileName(seriesTitle) + "-poster.jpg");
    bool posterSaved = false;
    finishWithPosterAndInfo(posterUrl, posterPath, infoDirectory, "Série", metadata, seriesUrl,
                            allEpisodes, posterSaved);
    std::string fileLabel = "Arquivo: " + baseName(outPath) + "\nPasta: " + dirName(outPath) + "\n";
    std::lock_guard<std::mutex> lock(task.m);
    task.ok = true;
    task.progress = 1.0;
    task.status = "Concluído";
    task.message = "Salvo em " + outPath + (posterSaved ? " (+ pôster)" : "");
    task.info = fileLabel + "Concluído" + (posterSaved ? " · pôster: " + baseName(posterPath) : " (sem pôster)");
}

void runSeasonDownload(Task& task, const std::string& seriesTitle, const std::string& seriesUrl,
                       const std::vector<Episode>& seasonEpisodes, const std::string& downloadFolder,
                       bool createSubfolders, DetailMetadata metadata,
                       const std::vector<Episode>& allEpisodes, const std::string& posterHint) {
    std::string seriesFolder = downloadFolder;
    if (createSubfolders) seriesFolder = joinPath(downloadFolder, sanitizeFileName(seriesTitle));
    makeDirs(seriesFolder);
    if (metadata.title.empty() && !seriesUrl.empty()) {
        std::string seriesHtml, seriesErr;
        if (httpGet(seriesUrl, seriesHtml, seriesErr)) metadata = parseDetailMetadata(seriesHtml, seriesTitle);
    }
    if (metadata.title.empty()) metadata.title = seriesTitle;
    std::string posterUrl = !posterHint.empty() ? posterHint : metadata.posterUrl;
    std::string posterPath = joinPath(seriesFolder, sanitizeFileName(seriesTitle) + "-poster.jpg");
    bool posterSaved = false;
    std::vector<std::string> failures;
    int total = static_cast<int>(seasonEpisodes.size());
    for (int i = 0; i < total; ++i) {
        const Episode& ep = seasonEpisodes[static_cast<size_t>(i)];
        std::string label = "T" + std::to_string(ep.season) + " E" + std::to_string(ep.number);
        if (!ep.version.empty()) label += " (" + ep.version + ")";
        std::string fileName = sanitizeFileName(seriesTitle + " - " + label) + ".mp4";
        std::string outPath = createSubfolders
                                  ? joinPath(joinPath(seriesFolder, "Temporada " + std::to_string(ep.season)),
                                             fileName)
                                  : joinPath(downloadFolder, fileName);
        std::string prefix = "Episódio " + std::to_string(i + 1) + "/" + std::to_string(total) +
                             " · " + label + " baixando...";
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.downloadingUrl = ep.url;
            task.status = prefix;
        }
        std::string html, err;
        if (downloadOneMp4(task, ep.url, outPath, prefix, html, err)) {
            finishWithPosterAndInfo(posterUrl, posterPath, seriesFolder, "Série", metadata, seriesUrl,
                                    allEpisodes, posterSaved);
        } else {
            failures.push_back(label + ": " + err);
        }
    }
    std::lock_guard<std::mutex> lock(task.m);
    int succeeded = total - static_cast<int>(failures.size());
    task.ok = succeeded > 0;
    task.progress = total > 0 ? static_cast<double>(succeeded) / static_cast<double>(total) : 1.0;
    task.status = succeeded == total ? "Concluído" : "Concluído com falhas";
    if (failures.empty()) {
        task.message = "Temporada concluída: " + std::to_string(succeeded) + "/" +
                       std::to_string(total) + " episódio(s) em " + seriesFolder +
                       (posterSaved ? " (+ pôster)" : "");
    } else {
        std::string failureText;
        for (size_t i = 0; i < failures.size(); ++i) {
            if (i) failureText += "; ";
            failureText += failures[i];
        }
        task.message = "Temporada: " + std::to_string(succeeded) + "/" + std::to_string(total) +
                       " episódio(s) baixado(s). Falhas: " + failureText;
    }
    task.info = task.message;
}

// ---------- listing / search / filters workers ----------

struct ListResult {
    bool ok = false;
    std::string message;
    std::vector<Item> items;
};

ListResult fetchListingUrl(const std::string& url) {
    ListResult res;
    std::string html, err;
    if (!httpGet(url, html, err)) {
        res.message = "Erro ao listar: " + err;
        return res;
    }
    res.items = parseCards(html);
    res.ok = true;
    return res;
}

ListResult fetchListing(int kind, int page) {
    std::string base = kind == 0 ? "/filmes" : "/series";
    std::string url = std::string(kBase) + base;
    if (page > 1) url += "/pagina/" + std::to_string(page);
    ListResult res = fetchListingUrl(url);
    if (res.ok && res.items.empty()) res.message = "Nenhum título encontrado nesta página.";
    return res;
}

ListResult fetchListingAll(int page) {
    ListResult filmes = fetchListing(0, page);
    ListResult series = fetchListing(1, page);
    ListResult res;
    res.ok = filmes.ok || series.ok;
    std::set<std::string> seen;
    for (const Item& it : filmes.items)
        if (seen.insert(it.url).second) res.items.push_back(it);
    for (const Item& it : series.items)
        if (seen.insert(it.url).second) res.items.push_back(it);
    std::sort(res.items.begin(), res.items.end(),
              [](const Item& a, const Item& b) { return a.title < b.title; });
    if (!filmes.message.empty() && filmes.items.empty()) res.message = filmes.message;
    if (res.items.empty() && res.message.empty()) res.message = "Nenhum título encontrado nesta página.";
    return res;
}

ListResult fetchGenreListing(const std::string& slug, int tabKind) {
    ListResult res;
    res.ok = true;
    std::set<std::string> seen;
    auto appendFrom = [&](const std::string& url) {
        ListResult part = fetchListingUrl(url);
        for (const Item& it : part.items)
            if (seen.insert(it.url).second) res.items.push_back(it);
    };
    if (tabKind == 0 || tabKind == 1)
        appendFrom(std::string(kBase) + "/filmes/genero/" + slug);
    if (tabKind == 0 || tabKind == 2)
        appendFrom(std::string(kBase) + "/series/genero/" + slug);
    if (res.items.empty()) res.message = "Nenhum título encontrado neste gênero.";
    return res;
}

ListResult searchTitles(const std::string& query, Task& task) {
    ListResult res;
    std::string norm = normalizeForSearch(query);
    std::vector<std::string> tokens;
    {
        std::string cur;
        for (char c : norm) {
            if (std::isspace(static_cast<unsigned char>(c))) {
                if (!cur.empty()) {
                    tokens.push_back(cur);
                    cur.clear();
                }
            } else {
                cur += c;
            }
        }
        if (!cur.empty()) tokens.push_back(cur);
    }
    if (tokens.empty()) {
        res.message = "Digite um termo para pesquisar.";
        return res;
    }
    static std::string filmesXml, seriesXml;
    {
        std::lock_guard<std::mutex> lock(task.m);
        task.status = "Carregando catálogo de filmes...";
    }
    if (filmesXml.empty()) {
        std::string err;
        if (!httpGet(std::string(kBase) + "/filme/sitemap/0.xml", filmesXml, err)) {
            res.message = "Erro ao carregar filmes: " + err;
            return res;
        }
        std::lock_guard<std::mutex> lock(task.m);
        task.status = "Carregando catálogo de séries...";
    }
    if (seriesXml.empty()) {
        std::string err;
        if (!httpGet(std::string(kBase) + "/serie/sitemap/0.xml", seriesXml, err)) {
            res.message = "Erro ao carregar séries: " + err;
            return res;
        }
    }
    std::string querySlug;
    for (size_t i = 0; i < tokens.size(); ++i) {
        if (i) querySlug += '-';
        querySlug += tokens[i];
    }
    struct Found {
        Item item;
        int score;
        size_t len;
    };
    std::vector<Found> found;
    auto scan = [&](const std::string& xml, const std::string& prefix, const std::string& type) {
        size_t pos = 0;
        while (true) {
            size_t p = xml.find("<loc>" + prefix, pos);
            if (p == std::string::npos) break;
            size_t s = p + 5;
            size_t e = xml.find("</loc>", s);
            if (e == std::string::npos) break;
            std::string loc = xml.substr(s, e - s);
            pos = e + 6;
            std::string slug = loc.substr(prefix.size());
            std::string slugLower = toLower(slug);
            bool match = true;
            for (const auto& tok : tokens) {
                if (slugLower.find(tok) == std::string::npos) {
                    match = false;
                    break;
                }
            }
            if (!match) continue;
            Item it;
            std::string year;
            if (slug.size() > 5 && slug[slug.size() - 5] == '-' &&
                std::all_of(slug.end() - 4, slug.end(),
                            [](char c) { return std::isdigit(static_cast<unsigned char>(c)); }))
                year = slug.substr(slug.size() - 4);
            it.title = prettifySlug(slug);
            it.meta = year;
            it.type = type;
            it.url = loc;
            int score = slugLower == querySlug ? 0 : (slugLower.rfind(querySlug, 0) == 0 ? 1 : 2);
            found.push_back({std::move(it), score, slugLower.size()});
        }
    };
    scan(filmesXml, std::string(kBase) + "/filme/", "Filme");
    scan(seriesXml, std::string(kBase) + "/serie/", "Série");
    std::sort(found.begin(), found.end(), [](const Found& a, const Found& b) {
        if (a.score != b.score) return a.score < b.score;
        if (a.len != b.len) return a.len < b.len;
        return a.item.title < b.item.title;
    });
    if (found.size() > 80) found.resize(80);
    for (auto& f : found) res.items.push_back(std::move(f.item));
    res.ok = true;
    if (res.items.empty()) res.message = "Nenhum resultado para \"" + query + "\".";
    return res;
}

bool titleMatchesQuery(const std::string& title, const std::string& query) {
    std::string normTitle = normalizeForSearch(title);
    std::string normQuery = normalizeForSearch(query);
    std::istringstream input(normQuery);
    std::string token;
    while (input >> token) {
        if (normTitle.find(token) == std::string::npos) return false;
    }
    return true;
}

std::string urlEncodeQuery(const std::string& s) {
    static const char* hex = "0123456789ABCDEF";
    std::string out;
    for (unsigned char c : s) {
        if (std::isalnum(c) || c == '-' || c == '_' || c == '.' || c == '~') {
            out += static_cast<char>(c);
        } else {
            out += '%';
            out += hex[(c >> 4) & 0xF];
            out += hex[c & 0xF];
        }
    }
    return out;
}

void appendUtf8(std::string& out, unsigned int codePoint) {
    if (codePoint < 0x80) {
        out += static_cast<char>(codePoint);
    } else if (codePoint < 0x800) {
        out += static_cast<char>(0xC0 | (codePoint >> 6));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    } else {
        out += static_cast<char>(0xE0 | (codePoint >> 12));
        out += static_cast<char>(0x80 | ((codePoint >> 6) & 0x3F));
        out += static_cast<char>(0x80 | (codePoint & 0x3F));
    }
}

// Lê a string JSON que começa em json[quotePos]=='"' (com escapes) até a aspa final.
std::string parseJsonStringValue(const std::string& json, size_t quotePos) {
    std::string out;
    size_t i = quotePos + 1;
    while (i < json.size()) {
        char c = json[i];
        if (c == '"') break;
        if (c == '\\' && i + 1 < json.size()) {
            char e = json[i + 1];
            if (e == 'u' && i + 5 < json.size()) {
                unsigned int cp = static_cast<unsigned int>(
                    std::strtol(json.substr(i + 2, 4).c_str(), nullptr, 16));
                i += 6;
                if (cp >= 0xD800 && cp <= 0xDBFF && i + 5 < json.size() &&
                    json[i] == '\\' && json[i + 1] == 'u') {
                    unsigned int low = static_cast<unsigned int>(
                        std::strtol(json.substr(i + 2, 4).c_str(), nullptr, 16));
                    if (low >= 0xDC00 && low <= 0xDFFF) {
                        cp = 0x10000 + ((cp - 0xD800) << 10) + (low - 0xDC00);
                        i += 6;
                    }
                }
                if (cp >= 0x10000) {
                    out += static_cast<char>(0xF0 | (cp >> 18));
                    out += static_cast<char>(0x80 | ((cp >> 12) & 0x3F));
                    out += static_cast<char>(0x80 | ((cp >> 6) & 0x3F));
                    out += static_cast<char>(0x80 | (cp & 0x3F));
                } else {
                    appendUtf8(out, cp);
                }
                continue;
            }
            switch (e) {
                case 'n': out += '\n'; break;
                case 't': out += '\t'; break;
                case 'r': out += '\r'; break;
                case 'b': out += '\b'; break;
                case 'f': out += '\f'; break;
                default: out += e; break;
            }
            i += 2;
            continue;
        }
        out += c;
        ++i;
    }
    return out;
}

// TVmaze (api.tvmaze.com): gratuita e sem cadastro. Retorna os nomes das séries
// em que o ator/atriz atuou (via /people/{id}/castcredits?embed=show).
std::vector<std::string> fetchTvMazeShowNamesForActor(const std::string& actorName, Task& task) {
    std::vector<std::string> names;
    {
        std::lock_guard<std::mutex> lock(task.m);
        task.status = "Consultando elenco de séries no TVmaze...";
    }
    std::string peopleJson, err;
    std::string peopleUrl = "https://api.tvmaze.com/search/people?q=" + urlEncodeQuery(actorName);
    if (!httpGet(peopleUrl, peopleJson, err)) return names;
    size_t personPos = peopleJson.find("\"person\"");
    if (personPos == std::string::npos) return names;
    size_t idPos = peopleJson.find("\"id\":", personPos);
    if (idPos == std::string::npos) return names;
    long personId = std::strtol(peopleJson.c_str() + idPos + 5, nullptr, 10);
    if (personId <= 0) return names;
    std::string creditsJson;
    std::string creditsUrl = "https://api.tvmaze.com/people/" + std::to_string(personId) +
                             "/castcredits?embed=show";
    if (!httpGet(creditsUrl, creditsJson, err)) return names;
    size_t pos = 0;
    while (true) {
        size_t showPos = creditsJson.find("\"show\":{\"href\"", pos);
        if (showPos == std::string::npos) break;
        size_t namePos = creditsJson.find("\"name\":\"", showPos);
        if (namePos == std::string::npos) break;
        std::string name = parseJsonStringValue(creditsJson, namePos + 7);
        pos = namePos + 8;
        if (!name.empty() && std::find(names.begin(), names.end(), name) == names.end())
            names.push_back(name);
    }
    return names;
}

// Fotos do elenco da série no TVmaze (primeiros 6 com imagem): nome -> URL da foto.
// Só usa a série cujo nome no TVmaze coincide (normalizado) com o título do catálogo.
std::vector<std::pair<std::string, std::string>> fetchTvMazeCastPhotos(const std::string& showTitle) {
    std::vector<std::pair<std::string, std::string>> out;
    std::string searchJson, err;
    std::string searchUrl = "https://api.tvmaze.com/search/shows?q=" + urlEncodeQuery(showTitle);
    if (!httpGet(searchUrl, searchJson, err)) return out;
    std::string wantedTitle = normalizeForSearch(showTitle);
    long showId = 0;
    size_t searchPos = 0;
    while (showId <= 0) {
        size_t showPos = searchJson.find("\"show\":{", searchPos);
        if (showPos == std::string::npos) break;
        size_t segmentEnd = searchJson.find("\"show\":{", showPos + 1);
        if (segmentEnd == std::string::npos) segmentEnd = searchJson.size();
        if (segmentEnd > showPos + 1500) segmentEnd = showPos + 1500;
        std::string segment = searchJson.substr(showPos, segmentEnd - showPos);
        searchPos = showPos + 1;
        size_t idPos = segment.find("\"id\":");
        size_t namePos = segment.find("\"name\":\"");
        if (idPos == std::string::npos || namePos == std::string::npos) continue;
        long candidateId = std::strtol(segment.c_str() + idPos + 5, nullptr, 10);
        std::string candidateName = parseJsonStringValue(segment, namePos + 7);
        if (candidateId > 0 && normalizeForSearch(candidateName) == wantedTitle) showId = candidateId;
    }
    if (showId <= 0) return out;
    std::string castJson;
    std::string castUrl = "https://api.tvmaze.com/shows/" + std::to_string(showId) + "/cast?embed=person";
    if (!httpGet(castUrl, castJson, err)) return out;
    size_t pos = 0;
    while (out.size() < 6) {
        size_t personPos = castJson.find("\"person\":{", pos);
        if (personPos == std::string::npos) break;
        size_t segmentEnd = castJson.find("\"person\":{", personPos + 1);
        if (segmentEnd == std::string::npos) segmentEnd = castJson.size();
        if (segmentEnd > personPos + 2500) segmentEnd = personPos + 2500;
        std::string segment = castJson.substr(personPos, segmentEnd - personPos);
        pos = personPos + 1;
        size_t namePos = segment.find("\"name\":\"");
        size_t imagePos = segment.find("\"image\":{\"medium\":\"");
        if (namePos == std::string::npos || imagePos == std::string::npos) continue;
        std::string name = parseJsonStringValue(segment, namePos + 7);
        std::string image = parseJsonStringValue(segment, imagePos + 19);
        if (!name.empty() && !image.empty()) out.push_back({name, image});
    }
    return out;
}

ListResult applyFilters(Task& task, const std::vector<Item>& baseItems, int tabKind,
                        const std::string& searchQuery, const std::string& yearFilter,
                        const std::string& genreSlug, const std::string& actorFilter,
                        const std::string& subgenreFilter, const std::string& directorFilter) {
    ListResult res;
    res.ok = true;
    std::vector<Item> items = baseItems;
    if (!genreSlug.empty()) {
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.status = "Carregando gênero...";
        }
        ListResult genreResult = fetchGenreListing(genreSlug, tabKind);
        items = genreResult.items;
        if (!searchQuery.empty()) {
            std::vector<Item> filtered;
            for (const Item& it : items)
                if (titleMatchesQuery(it.title, searchQuery)) filtered.push_back(it);
            items = filtered;
        }
    }
    if (!trim(yearFilter).empty()) {
        std::vector<Item> filtered;
        for (const Item& it : items) {
            if (yearMatchesFilter(extractYear(it.meta), yearFilter)) filtered.push_back(it);
        }
        items = filtered;
    }
    if (!trim(actorFilter).empty() || !trim(subgenreFilter).empty() ||
        !trim(directorFilter).empty()) {
        std::string wantedActor = normalizeForSearch(actorFilter);
        std::string wantedSubgenre = normalizeForSearch(subgenreFilter);
        std::string wantedDirector = normalizeForSearch(directorFilter);
        bool needActor = !wantedActor.empty();
        std::vector<std::string> tvMazeShows;
        if (needActor) tvMazeShows = fetchTvMazeShowNamesForActor(actorFilter, task);
        auto matchesTvMaze = [&](const Item& item) {
            for (const std::string& showName : tvMazeShows) {
                if (titleMatchesQuery(item.title, showName)) return true;
            }
            return false;
        };
        std::vector<Item> filtered;
        int fetched = 0;
        for (const Item& it : items) {
            bool tvMatch = needActor && it.type == "Série" && matchesTvMaze(it);
            bool actorOk = !needActor || tvMatch;
            bool subgenreOk = trim(subgenreFilter).empty();
            bool directorOk = trim(directorFilter).empty();
            bool needFetch = !actorOk || !subgenreOk || !directorOk;
            if (needFetch) {
                // Itens além do limite não são verificados (documentado no README).
                if (fetched >= kActorCheckLimit) continue;
                ++fetched;
                {
                    std::lock_guard<std::mutex> lock(task.m);
                    task.status = "Verificando detalhes... " + std::to_string(fetched) + "/" +
                                  std::to_string(kActorCheckLimit) + " · " + it.title;
                }
                std::string html, err;
                if (!httpGet(it.url, html, err)) continue;
                DetailMetadata metadata = parseDetailMetadata(html, it.title);
                if (!actorOk) {
                    actorOk = !metadata.castText.empty() &&
                              normalizeForSearch(metadata.castText).find(wantedActor) !=
                                  std::string::npos;
                }
                if (!subgenreOk) {
                    for (const std::string& genre : metadata.genres) {
                        if (normalizeForSearch(genre).find(wantedSubgenre) != std::string::npos) {
                            subgenreOk = true;
                            break;
                        }
                    }
                }
                if (!directorOk) {
                    directorOk = normalizeForSearch(metadata.directorText).find(wantedDirector) !=
                                 std::string::npos;
                }
            }
            if (actorOk && subgenreOk && directorOk) filtered.push_back(it);
        }
        res.message = std::to_string(filtered.size()) +
                      " resultado(s) com os filtros de detalhe (séries por ator via TVmaze; "
                      "demais casos pelo site, primeiros " +
                      std::to_string(kActorCheckLimit) + " itens verificados).";
        items = filtered;
    }
    res.items = items;
    if (res.items.empty() && res.message.empty())
        res.message = "Nenhum resultado com os filtros aplicados.";
    return res;
}

std::vector<GenreOption> fetchGenreOptions() {
    std::map<std::string, GenreOption> merged;
    std::vector<std::string> order;
    auto mergeFrom = [&](const std::string& url, const std::string& prefix) {
        std::string html, err;
        if (!httpGet(url, html, err)) return;
        for (const GenreOption& option : parseGenreLinks(html, prefix)) {
            if (merged.find(option.slug) == merged.end()) {
                merged[option.slug] = option;
                order.push_back(option.slug);
            }
        }
    };
    mergeFrom(std::string(kBase) + "/filmes", "/filmes/genero/");
    mergeFrom(std::string(kBase) + "/series", "/series/genero/");
    std::vector<GenreOption> out;
    for (const std::string& slug : order) out.push_back(merged[slug]);
    return out;
}

// ---------- image loader ----------

enum ImageMode { kImagePortraitThumb = 0, kImageCardLandscape = 1, kImageHeroBackdrop = 2,
                 kImagePosterLarge = 3, kImagePortraitBig = 4, kImageCardPoster = 5,
                 kImageSquareThumb = 6, kImageThumbSmall = 7, kImageThumbWide = 8 };

struct App;

GdkPixbuf* makePixbufForMode(const GdkPixbuf* src, int mode) {
    if (!src) return nullptr;
    int srcW = gdk_pixbuf_get_width(src);
    int srcH = gdk_pixbuf_get_height(src);
    if (srcW <= 0 || srcH <= 0) return nullptr;
    if (mode == kImageCardLandscape || mode == kImageCardPoster || mode == kImageHeroBackdrop ||
        mode == kImageSquareThumb || mode == kImageThumbSmall || mode == kImageThumbWide) {
        int targetW = mode == kImageCardLandscape ? 300
                      : (mode == kImageCardPoster   ? kCardImageW
                         : (mode == kImageSquareThumb ? 96
                            : (mode == kImageThumbSmall ? 120
                               : (mode == kImageThumbWide ? 384 : 1000))));
        int targetH = mode == kImageCardLandscape ? 169
                      : (mode == kImageCardPoster   ? kCardImageH
                         : (mode == kImageSquareThumb ? 96
                            : (mode == kImageThumbSmall ? 68
                               : (mode == kImageThumbWide ? 216 : 300))));
        double targetAspect = static_cast<double>(targetW) / static_cast<double>(targetH);
        double srcAspect = static_cast<double>(srcW) / static_cast<double>(srcH);
        int cropW = srcW, cropH = srcH, cropX = 0, cropY = 0;
        if (srcAspect > targetAspect) {
            cropW = static_cast<int>(srcH * targetAspect);
            cropX = (srcW - cropW) / 2;
        } else {
            cropH = static_cast<int>(srcW / targetAspect);
            cropY = (srcH - cropH) / 2;
        }
        GdkPixbuf* cropped = gdk_pixbuf_new_subpixbuf(const_cast<GdkPixbuf*>(src), cropX, cropY,
                                                      cropW, cropH);
        if (!cropped) return nullptr;
        GdkPixbuf* scaled = gdk_pixbuf_scale_simple(cropped, targetW, targetH, GDK_INTERP_BILINEAR);
        g_object_unref(cropped);
        return scaled;
    }
    if (mode == kImagePosterLarge) {
        int targetH = 620;
        int targetW = static_cast<int>(srcW * targetH / srcH);
        if (targetW < 1) targetW = 1;
        return gdk_pixbuf_scale_simple(src, targetW, targetH, GDK_INTERP_BILINEAR);
    }
    if (mode == kImagePortraitBig)
        return gdk_pixbuf_scale_simple(src, 170, 255, GDK_INTERP_BILINEAR);
    return gdk_pixbuf_scale_simple(src, 130, 195, GDK_INTERP_BILINEAR);
}

GdkPixbuf* decodePixbuf(const std::string& data) {
    if (data.empty()) return nullptr;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    GError* err = nullptr;
    bool ok = gdk_pixbuf_loader_write(loader, reinterpret_cast<const guchar*>(data.data()),
                                      data.size(), &err) != FALSE &&
              gdk_pixbuf_loader_close(loader, &err) != FALSE;
    if (err) g_error_free(err);
    GdkPixbuf* pb = ok ? gdk_pixbuf_loader_get_pixbuf(loader) : nullptr;
    if (pb) g_object_ref(pb);
    g_object_unref(loader);
    return pb;
}

struct ImgJob {
    GtkWidget* image = nullptr;
    std::string url;
    int mode = kImagePortraitThumb;
};

enum ImageQueueKind { kQueueImage = 0, kQueueDetail = 1 };

std::map<std::string, GdkPixbuf*> g_posterCache;
std::deque<ImgJob> g_imgQueue;
int g_imgActive = 0;
std::deque<ImgJob> g_detailQueue;
int g_detailActive = 0;

void launchNextImage();
void launchNextDetail();

struct ImgJobDone {
    GtkWidget* image;
    std::string url;
    int mode;
    std::string data;
};

gboolean onImgJobDone(gpointer p) {
    auto* d = static_cast<ImgJobDone*>(p);
    GdkPixbuf* pb = decodePixbuf(d->data);
    if (pb) {
        GdkPixbuf* thumb = makePixbufForMode(pb, d->mode);
        g_object_unref(pb);
        if (thumb) {
            std::string cacheKey = d->url + "#" + std::to_string(d->mode);
            auto it = g_posterCache.find(cacheKey);
            if (it == g_posterCache.end()) g_posterCache[cacheKey] = g_object_ref(thumb);
            if (d->image && GTK_IS_IMAGE(d->image))
                gtk_image_set_from_pixbuf(GTK_IMAGE(d->image), g_posterCache[cacheKey]);
            g_object_unref(thumb);
        }
    }
    if (d->image) g_object_unref(d->image);
    --g_imgActive;
    delete d;
    launchNextImage();
    return G_SOURCE_REMOVE;
}

void launchNextImage() {
    while (g_imgActive < 6 && !g_imgQueue.empty()) {
        ImgJob job = g_imgQueue.front();
        g_imgQueue.pop_front();
        ++g_imgActive;
        std::thread([job]() {
            std::string data, err;
            httpGet(job.url, data, err);
            auto* done = new ImgJobDone{job.image, job.url, job.mode, std::move(data)};
            g_idle_add(onImgJobDone, done);
        }).detach();
    }
}

void requestImageMode(GtkWidget* image, const std::string& url, int mode) {
    if (!image || url.empty()) return;
    std::string cacheKey = url + "#" + std::to_string(mode);
    auto it = g_posterCache.find(cacheKey);
    if (it != g_posterCache.end()) {
        if (GTK_IS_IMAGE(image)) gtk_image_set_from_pixbuf(GTK_IMAGE(image), it->second);
        return;
    }
    g_object_ref(image);
    g_imgQueue.push_back(ImgJob{image, url, mode});
    launchNextImage();
}

struct DetailJobDone {
    GtkWidget* image;
    std::string poster;
    int mode;
};

gboolean onDetailJobDone(gpointer p) {
    auto* d = static_cast<DetailJobDone*>(p);
    --g_detailActive;
    if (!d->poster.empty()) requestImageMode(d->image, d->poster, d->mode);
    if (d->image) g_object_unref(d->image);
    delete d;
    launchNextDetail();
    return G_SOURCE_REMOVE;
}

void launchNextDetail() {
    while (g_detailActive < 4 && !g_detailQueue.empty()) {
        ImgJob job = g_detailQueue.front();
        g_detailQueue.pop_front();
        ++g_detailActive;
        std::thread([job]() {
            std::string html, err, poster;
            if (httpGet(job.url, html, err)) poster = extractPoster(html);
            auto* done = new DetailJobDone{job.image, poster, job.mode};
            g_idle_add(onDetailJobDone, done);
        }).detach();
    }
}

void requestItemImage(GtkWidget* image, const std::string& poster, const std::string& pageUrl, int mode) {
    if (!image) return;
    if (!poster.empty()) {
        requestImageMode(image, poster, mode);
        return;
    }
    if (pageUrl.empty()) return;
    g_object_ref(image);
    g_detailQueue.push_back(ImgJob{image, pageUrl, mode});
    launchNextDetail();
}

void clearImageQueue() {
    for (auto& job : g_imgQueue)
        if (job.image) g_object_unref(job.image);
    g_imgQueue.clear();
}

void clearDetailQueue() {
    for (auto& job : g_detailQueue)
        if (job.image) g_object_unref(job.image);
    g_detailQueue.clear();
}

void setLocalImage(GtkWidget* image, const std::string& path, int mode) {
    std::string data;
    if (!readWholeFile(path, data)) return;
    GdkPixbuf* pb = decodePixbuf(data);
    if (!pb) return;
    GdkPixbuf* scaled = makePixbufForMode(pb, mode);
    g_object_unref(pb);
    if (scaled) {
        if (GTK_IS_IMAGE(image)) gtk_image_set_from_pixbuf(GTK_IMAGE(image), scaled);
        g_object_unref(scaled);
    }
}

// ---------- App / UI ----------

struct App {
    GtkWidget* window = nullptr;
    GtkWidget* searchEntry = nullptr;
    GtkWidget* searchBtn = nullptr;
    GtkWidget* filterBtn = nullptr;
    GtkWidget* filterPopover = nullptr;
    GtkWidget* filterYearEntry = nullptr;
    GtkWidget* filterGenreCombo = nullptr;
    GtkWidget* filterActorEntry = nullptr;
    GtkWidget* filterSubgenreEntry = nullptr;
    GtkWidget* filterDirectorEntry = nullptr;

    GtkWidget* listView = nullptr;
    GtkWidget* flowBox = nullptr;
    GtkWidget* continueFlowBox = nullptr;
    GtkWidget* continueSectionTitle = nullptr;
    GtkWidget* favoritesFlowBox = nullptr;
    GtkWidget* favoritesEmptyLabel = nullptr;
    GtkWidget* watchLaterFlowBox = nullptr;
    GtkWidget* watchLaterEmptyLabel = nullptr;
    GtkWidget* viewStack = nullptr;
    GtkWidget* mainStack = nullptr;
    GtkWidget* statusLabel = nullptr;
    GtkWidget* statusIcon = nullptr;
    GtkWidget* speedLabel = nullptr;
    GtkWidget* infoLabel = nullptr;
    GtkWidget* progress = nullptr;
    GtkWidget* prevBtn = nullptr;
    GtkWidget* nextBtn = nullptr;
    GtkWidget* pageLabel = nullptr;
    GtkWidget* viewToggleBtn = nullptr;

    GtkWidget* navHomeBtn = nullptr;
    GtkWidget* navDownloadsBtn = nullptr;
    GtkWidget* navLibraryBtn = nullptr;
    GtkWidget* navFavoritesBtn = nullptr;
    GtkWidget* navWatchLaterBtn = nullptr;
    GtkWidget* navSettingsBtn = nullptr;

    GtkWidget* heroImage = nullptr;
    GtkWidget* heroTitleLabel = nullptr;
    GtkWidget* heroMetaLabel = nullptr;
    GtkWidget* heroSubLabel = nullptr;
    GtkWidget* heroDownloadBtn = nullptr;
    GtkWidget* heroWatchBtn = nullptr;
    GtkWidget* heroPosterBtn = nullptr;

    GtkWidget* tabButtons[4] = {nullptr, nullptr, nullptr, nullptr};

    GtkWidget* seriesPoster = nullptr;
    GtkWidget* seriesTypeBadge = nullptr;
    GtkWidget* seriesTitleLabel = nullptr;
    GtkWidget* seriesBreadcrumbLabel = nullptr;
    GtkWidget* seriesMetaLabel = nullptr;
    GtkWidget* seriesSynopsisLabel = nullptr;
    GtkWidget* seasonCombo = nullptr;
    GtkWidget* detailSeasonRow = nullptr;
    GtkWidget* episodesList = nullptr;
    GtkWidget* episodesScroll = nullptr;
    GtkWidget* episodesTitleLabel = nullptr;
    GtkWidget* detailDownloadBtn = nullptr;
    GtkWidget* detailWatchBtn = nullptr;
    GtkWidget* detailFavBtn = nullptr;
    GtkWidget* detailLaterBtn = nullptr;
    GtkWidget* trailerImage = nullptr;
    GtkWidget* fichaLabel = nullptr;
    GtkWidget* seriesCastBox = nullptr;

    GtkWidget* downloadsStatusLabel = nullptr;
    GtkWidget* downloadsInfoLabel = nullptr;
    GtkWidget* downloadsProgress = nullptr;
    GtkWidget* downloadsHistory = nullptr;

    GtkWidget* libraryFolderLabel = nullptr;
    GtkWidget* libraryList = nullptr;

    GtkWidget* settingsFolderEntry = nullptr;
    GtkWidget* settingsSubfoldersCheck = nullptr;
    GtkWidget* settingsAccentButton = nullptr;
    GtkWidget* settingsStatusLabel = nullptr;
    GtkCssProvider* cssProvider = nullptr;

    GtkListStore* listStore = nullptr;

    std::vector<Item> items;
    int page = 1;
    int tab = 0;  // 0 Todos, 1 Filmes, 2 Séries
    bool modeSearch = false;
    std::string lastQuery;

    std::string selectedTitle;
    std::string selectedType;
    std::string selectedUrl;
    std::string selectedPoster;
    std::string selectedMeta;

    bool busy = false;
    bool listViewMode = false;
    bool inSeriesPage = false;

    Item currentSeries;
    std::string seriesTitle;
    std::string seriesMeta;
    std::string seriesPosterUrl;
    DetailMetadata seriesMetadata;
    std::vector<Episode> seriesEpisodes;
    std::vector<int> seasons;
    bool updatingSeasons = false;

    std::vector<GenreOption> genreOptions;
    bool genresRequested = false;
    bool genresLoaded = false;

    std::vector<std::string> downloadHistory;
    std::map<std::string, GtkWidget*> cardProgressByUrl;

    Settings settings;
    Task task;
};

void addClass(GtkWidget* widget, const char* className) {
    if (widget) gtk_style_context_add_class(gtk_widget_get_style_context(widget), className);
}

void removeClass(GtkWidget* widget, const char* className) {
    if (widget) gtk_style_context_remove_class(gtk_widget_get_style_context(widget), className);
}

void setLabelText(GtkWidget* label, const std::string& text) {
    if (label) gtk_label_set_text(GTK_LABEL(label), text.c_str());
}

void setStatusIcon(App* a, const std::string& symbol, bool isError) {
    if (!a->statusIcon) return;
    gtk_label_set_text(GTK_LABEL(a->statusIcon), symbol.c_str());
    removeClass(a->statusIcon, "status-error");
    if (isError) addClass(a->statusIcon, "status-error");
}

void setBusy(App* a, bool busy) {
    a->busy = busy;
    gtk_widget_set_sensitive(a->searchBtn, !busy);
    gtk_widget_set_sensitive(a->searchEntry, !busy);
    gtk_widget_set_sensitive(a->filterBtn, !busy);
    gtk_widget_set_sensitive(a->prevBtn, !busy && !a->modeSearch && a->page > 1);
    gtk_widget_set_sensitive(a->nextBtn, !busy && !a->modeSearch);
    gtk_widget_set_sensitive(a->flowBox, !busy);
    gtk_widget_set_sensitive(a->listView, !busy);
    gtk_widget_set_sensitive(a->heroDownloadBtn, !busy && !a->selectedUrl.empty());
    gtk_widget_set_sensitive(a->heroWatchBtn, !busy && !a->selectedUrl.empty());
    gtk_widget_set_sensitive(a->seasonCombo, !busy);
    gtk_widget_set_sensitive(a->episodesScroll, !busy);
    gtk_widget_set_sensitive(a->detailDownloadBtn, !busy);
}

template <typename Fn>
void startTask(App* a, TaskKind kind, const std::string& downloadingUrl, Fn fn) {
    if (a->busy) return;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->progress), 0.0);
    if (a->downloadsProgress)
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->downloadsProgress), 0.0);
    setStatusIcon(a, "…", false);
    setLabelText(a->speedLabel, "");
    {
        std::lock_guard<std::mutex> lock(a->task.m);
        a->task.reset();
        a->task.kind = kind;
        a->task.downloadingUrl = downloadingUrl;
    }
    setBusy(a, true);
    std::thread([a, fn]() mutable {
        fn(a->task);
        std::lock_guard<std::mutex> lock(a->task.m);
        a->task.done = true;
    }).detach();
}

void clearContainer(GtkWidget* container) {
    if (!container) return;
    GList* children = gtk_container_get_children(GTK_CONTAINER(container));
    for (GList* l = children; l; l = l->next) gtk_widget_destroy(GTK_WIDGET(l->data));
    g_list_free(children);
}

void setImagePlaceholder(GtkWidget* image) {
    if (!image || !GTK_IS_IMAGE(image)) return;
    gtk_image_set_from_icon_name(GTK_IMAGE(image), "image-x-generic", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 48);
}

GtkWidget* makeLabel(const std::string& text, const char* className, float xalign = 0.0f) {
    GtkWidget* label = gtk_label_new(text.c_str());
    gtk_label_set_xalign(GTK_LABEL(label), xalign);
    if (className) addClass(label, className);
    return label;
}

GtkWidget* makeNavButton(App* a, const char* iconName, const std::string& labelText) {
    GtkWidget* button = gtk_button_new();
    addClass(button, "sidebar-item");
    GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_start(box, 10);
    GtkWidget* icon = gtk_image_new_from_icon_name(iconName, GTK_ICON_SIZE_SMALL_TOOLBAR);
    gtk_box_pack_start(GTK_BOX(box), icon, FALSE, FALSE, 0);
    GtkWidget* label = gtk_label_new(labelText.c_str());
    gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
    gtk_box_pack_start(GTK_BOX(box), label, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(button), box);
    (void)a;
    return button;
}

void setActiveNav(App* a) {
    GtkWidget* buttons[6] = {a->navHomeBtn,   a->navDownloadsBtn, a->navLibraryBtn,
                             a->navFavoritesBtn, a->navWatchLaterBtn, a->navSettingsBtn};
    const char* visible = gtk_stack_get_visible_child_name(GTK_STACK(a->mainStack));
    std::string page = visible ? visible : "home";
    int activeIndex = 0;
    if (page == "downloads") activeIndex = 1;
    else if (page == "library") activeIndex = 2;
    else if (page == "favorites") activeIndex = 3;
    else if (page == "watchlater") activeIndex = 4;
    else if (page == "settings") activeIndex = 5;
    for (int i = 0; i < 6; ++i) {
        if (i == activeIndex) addClass(buttons[i], "sidebar-active");
        else removeClass(buttons[i], "sidebar-active");
    }
}

void showMainPage(App* a, const char* page) {
    gtk_stack_set_visible_child_name(GTK_STACK(a->mainStack), page);
    setActiveNav(a);
}

// ---------- local library scan ----------

struct LocalEntry {
    std::string path;
    std::string title;
    long long size = 0;
    bool isPart = false;
};

std::string readJsonTitulo(const std::string& jsonPath) {
    std::string content;
    if (!readWholeFile(jsonPath, content)) return "";
    size_t keyPos = content.find("\"titulo\"");
    if (keyPos == std::string::npos) return "";
    size_t colon = content.find(':', keyPos);
    if (colon == std::string::npos) return "";
    size_t quote = content.find('"', colon);
    if (quote == std::string::npos) return "";
    std::string out;
    for (size_t i = quote + 1; i < content.size(); ++i) {
        char c = content[i];
        if (c == '\\' && i + 1 < content.size()) {
            char next = content[++i];
            if (next == 'n') out += '\n';
            else if (next == 't') out += '\t';
            else out += next;
        } else if (c == '"') {
            break;
        } else {
            out += c;
        }
    }
    return out;
}

std::string infoTitleForLocalFile(const std::string& filePath) {
    std::string dir = dirName(filePath);
    std::string title = readJsonTitulo(joinPath(dir, "info.json"));
    if (!title.empty()) return title;
    return readJsonTitulo(joinPath(dirName(dir), "info.json"));
}

std::string localPosterForFile(const std::string& filePath) {
    std::string dir = dirName(filePath);
    std::string infoTitle = infoTitleForLocalFile(filePath);
    if (!infoTitle.empty()) {
        std::string candidate = joinPath(dir, sanitizeFileName(infoTitle) + "-poster.jpg");
        if (fileSizeOf(candidate) > 0) return candidate;
        candidate = joinPath(dirName(dir), sanitizeFileName(infoTitle) + "-poster.jpg");
        if (fileSizeOf(candidate) > 0) return candidate;
    }
    std::string stem = stripExtension(baseName(filePath));
    std::string candidate = joinPath(dir, stem + "-poster.jpg");
    if (fileSizeOf(candidate) > 0) return candidate;
    candidate = joinPath(dirName(dir), sanitizeFileName(stripExtension(baseName(filePath))) + "-poster.jpg");
    if (fileSizeOf(candidate) > 0) return candidate;
    // Pôster da série na pasta raiz, nomeado pela pasta pai.
    candidate = joinPath(dirName(dir), baseName(dirName(dir)) + "-poster.jpg");
    if (fileSizeOf(candidate) > 0) return candidate;
    candidate = joinPath(dir, sanitizeFileName(baseName(dirName(dir))) + "-poster.jpg");
    if (fileSizeOf(candidate) > 0) return candidate;
    return "";
}

void scanLocalRecursive(const std::string& dir, std::vector<LocalEntry>& out) {
    std::vector<std::string> names;
    if (!listDirectoryEntries(dir, names)) return;
    std::sort(names.begin(), names.end());
    for (const std::string& name : names) {
        std::string fullPath = joinPath(dir, name);
        if (pathIsDirectory(fullPath)) {
            scanLocalRecursive(fullPath, out);
            continue;
        }
        std::string lowerName = toLower(name);
        bool isPart = lowerName.size() > 5 && lowerName.compare(lowerName.size() - 5, 5, ".part") == 0;
        bool isMp4 = lowerName.size() > 4 && lowerName.compare(lowerName.size() - 4, 4, ".mp4") == 0;
        if (!isPart && !isMp4) continue;
        LocalEntry entry;
        entry.path = fullPath;
        entry.size = fileSizeOf(fullPath);
        if (entry.size < 0) entry.size = 0;
        entry.isPart = isPart;
        entry.title = infoTitleForLocalFile(fullPath);
        if (entry.title.empty()) {
            std::string displayName = name;
            if (isPart) displayName = stripExtension(displayName);
            entry.title = stripExtension(displayName);
        }
        out.push_back(entry);
    }
}

std::vector<LocalEntry> scanLocalLibrary(const std::string& folder) {
    std::vector<LocalEntry> out;
    if (!folder.empty() && pathIsDirectory(folder)) scanLocalRecursive(folder, out);
    std::sort(out.begin(), out.end(),
              [](const LocalEntry& a, const LocalEntry& b) { return a.path < b.path; });
    return out;
}

// ---------- watch history / favorites / watch later (cache local) ----------

struct WatchEntry {
    std::string key;
    std::string pageUrl;
    std::string type;
    std::string title;
    std::string posterUrl;
    std::string localPath;
    double position = 0.0;
    double duration = 0.0;
    bool played = false;
    bool favorite = false;
    bool watchLater = false;
    long long updated = 0;
};

std::string watchHistoryPath() {
    return joinPath(dirName(configFilePath()), "watch-history.txt");
}

std::string sanitizeWatchField(std::string s) {
    for (char& c : s) {
        if (c == '\t' || c == '\n' || c == '\r') c = ' ';
    }
    return s;
}

std::vector<std::string> splitWatchLine(const std::string& line) {
    std::vector<std::string> fields;
    size_t start = 0;
    while (true) {
        size_t tab = line.find('\t', start);
        if (tab == std::string::npos) {
            fields.push_back(line.substr(start));
            break;
        }
        fields.push_back(line.substr(start, tab - start));
        start = tab + 1;
    }
    return fields;
}

std::mutex g_watchMutex;

std::vector<WatchEntry> loadWatchStoreLocked() {
    std::vector<WatchEntry> entries;
    std::string content;
    if (!readWholeFile(watchHistoryPath(), content)) return entries;
    std::istringstream input(content);
    std::string line;
    while (std::getline(input, line)) {
        if (!line.empty() && line.back() == '\r') line.pop_back();
        if (line.empty()) continue;
        std::vector<std::string> f = splitWatchLine(line);
        if (f.size() < 11) continue;
        WatchEntry e;
        e.key = f[0];
        e.pageUrl = f[1];
        e.type = f[2];
        e.title = f[3];
        e.posterUrl = f[4];
        e.localPath = f[5];
        e.position = std::atof(f[6].c_str());
        e.duration = std::atof(f[7].c_str());
        e.played = f[8] == "1";
        e.favorite = f[9] == "1";
        e.watchLater = f[10] == "1";
        e.updated = std::atoll(f.size() > 11 ? f[11].c_str() : "0");
        if (!e.key.empty()) entries.push_back(e);
    }
    std::sort(entries.begin(), entries.end(),
              [](const WatchEntry& a, const WatchEntry& b) { return a.updated > b.updated; });
    return entries;
}

void saveWatchStoreLocked(const std::vector<WatchEntry>& entries) {
    std::string content;
    char numbers[128];
    for (const WatchEntry& e : entries) {
        std::snprintf(numbers, sizeof(numbers), "%.1f\t%.1f\t%d\t%d\t%d\t%lld\n", e.position,
                      e.duration, e.played ? 1 : 0, e.favorite ? 1 : 0, e.watchLater ? 1 : 0,
                      e.updated);
        std::string numbersText = numbers;
        for (char& c : numbersText) {
            if (c == ',') c = '.';
        }
        content += sanitizeWatchField(e.key) + "\t" + sanitizeWatchField(e.pageUrl) + "\t" +
                   sanitizeWatchField(e.type) + "\t" + sanitizeWatchField(e.title) + "\t" +
                   sanitizeWatchField(e.posterUrl) + "\t" + sanitizeWatchField(e.localPath) +
                   "\t" + numbersText;
    }
    makeDirs(dirName(watchHistoryPath()));
    writeWholeFile(watchHistoryPath(), content);
}

std::string watchKeyFor(const std::string& pageUrl, const std::string& localPath) {
    if (!localPath.empty()) return "local:" + localPath;
    return pageUrl;
}

// Retorna true se encontrou; mescla campos novos sem apagar progresso/flags existentes.
bool findWatchEntry(const std::string& key, WatchEntry& out) {
    std::lock_guard<std::mutex> lock(g_watchMutex);
    for (const WatchEntry& e : loadWatchStoreLocked()) {
        if (e.key == key) {
            out = e;
            return true;
        }
    }
    return false;
}

void upsertWatchEntry(WatchEntry entry) {
    if (entry.key.empty())
        entry.key = watchKeyFor(entry.pageUrl, entry.localPath);
    if (entry.key.empty()) return;
    std::lock_guard<std::mutex> lock(g_watchMutex);
    std::vector<WatchEntry> entries = loadWatchStoreLocked();
    entry.updated = static_cast<long long>(std::time(nullptr));
    for (WatchEntry& e : entries) {
        if (e.key == entry.key) {
            if (!entry.pageUrl.empty()) e.pageUrl = entry.pageUrl;
            if (!entry.type.empty()) e.type = entry.type;
            if (!entry.title.empty()) e.title = entry.title;
            if (!entry.posterUrl.empty()) e.posterUrl = entry.posterUrl;
            if (!entry.localPath.empty()) e.localPath = entry.localPath;
            if (entry.position > 0) e.position = entry.position;
            if (entry.duration > 0) e.duration = entry.duration;
            e.played = e.played || entry.played;
            e.favorite = e.favorite || entry.favorite;
            e.watchLater = e.watchLater || entry.watchLater;
            e.updated = entry.updated;
            saveWatchStoreLocked(entries);
            return;
        }
    }
    entries.insert(entries.begin(), entry);
    saveWatchStoreLocked(entries);
}

void setWatchFlag(const std::string& key, bool favoriteFlag, bool value, const WatchEntry& templ) {
    std::lock_guard<std::mutex> lock(g_watchMutex);
    std::vector<WatchEntry> entries = loadWatchStoreLocked();
    for (WatchEntry& e : entries) {
        if (e.key == key) {
            if (favoriteFlag) e.favorite = value;
            else e.watchLater = value;
            e.updated = static_cast<long long>(std::time(nullptr));
            if (!e.favorite && !e.watchLater && !e.played) {
                entries.erase(std::remove_if(entries.begin(), entries.end(),
                                             [&](const WatchEntry& x) { return x.key == key; }),
                              entries.end());
            }
            saveWatchStoreLocked(entries);
            return;
        }
    }
    if (value) {
        WatchEntry entry = templ;
        entry.key = key;
        if (favoriteFlag) entry.favorite = true;
        else entry.watchLater = true;
        entry.updated = static_cast<long long>(std::time(nullptr));
        entries.insert(entries.begin(), entry);
        saveWatchStoreLocked(entries);
    }
}

void updateWatchPosition(const std::string& key, double position, double duration) {
    if (key.empty()) return;
    std::lock_guard<std::mutex> lock(g_watchMutex);
    std::vector<WatchEntry> entries = loadWatchStoreLocked();
    for (WatchEntry& e : entries) {
        if (e.key == key) {
            if (position > 0) e.position = position;
            if (duration > 0) e.duration = duration;
            e.played = true;
            e.updated = static_cast<long long>(std::time(nullptr));
            saveWatchStoreLocked(entries);
            return;
        }
    }
}

void removeFromContinueWatching(const std::string& key) {
    std::lock_guard<std::mutex> lock(g_watchMutex);
    std::vector<WatchEntry> entries = loadWatchStoreLocked();
    std::vector<WatchEntry> kept;
    for (WatchEntry& e : entries) {
        if (e.key == key) {
            e.played = false;
            e.position = 0;
            e.duration = 0;
            if (e.favorite || e.watchLater) kept.push_back(e);
        } else {
            kept.push_back(e);
        }
    }
    saveWatchStoreLocked(kept);
}

std::vector<WatchEntry> loadWatchStore() {
    std::lock_guard<std::mutex> lock(g_watchMutex);
    return loadWatchStoreLocked();
}

std::string watchThumbPathForKey(const std::string& key) {
    unsigned long long hash = 1469598103934665603ULL;
    for (unsigned char c : key) {
        hash ^= c;
        hash *= 1099511628211ULL;
    }
    char buffer[32];
    std::snprintf(buffer, sizeof(buffer), "%016llx.jpg", hash);
    return joinPath(joinPath(dirName(configFilePath()), "thumbs"), buffer);
}

std::string shellQuote(const std::string& s) {
    std::string out = "'";
    for (char c : s) {
        if (c == '\'') out += "'\\''";
        else out += c;
    }
    out += "'";
    return out;
}

std::string formatSecondsForFfmpeg(double seconds) {
    char buffer[64];
    std::snprintf(buffer, sizeof(buffer), "%.1f", seconds);
    std::string text = buffer;
    for (char& c : text) {
        if (c == ',') c = '.';
    }
    return text;
}

bool captureFrameFromSource(const std::string& source, double positionSeconds,
                            const std::string& outPath) {
#ifdef _WIN32
    (void)source;
    (void)positionSeconds;
    (void)outPath;
    return false;
#else
    if (source.empty() || positionSeconds <= 0) return false;
    gchar* ffmpeg = g_find_program_in_path("ffmpeg");
    if (!ffmpeg) return false;
    g_free(ffmpeg);
    makeDirs(dirName(outPath));
    std::string tmpPath = outPath + ".tmp.jpg";
    auto tmpOk = [&]() { return fileSizeOf(tmpPath) > 1024; };
    std::string pos = formatSecondsForFfmpeg(positionSeconds);
    std::string fastSeek = "ffmpeg -hide_banner -loglevel error -ss " + pos + " -i " +
                           shellQuote(source) + " -frames:v 1 -q:v 3 -y " + shellQuote(tmpPath) +
                           " 2>/dev/null";
    int seekResult = std::system(fastSeek.c_str());
    (void)seekResult;
    if (!tmpOk()) {
        std::string accurateSeek = "ffmpeg -hide_banner -loglevel error -i " + shellQuote(source) +
                                   " -ss " + pos + " -frames:v 1 -q:v 3 -y " + shellQuote(tmpPath) +
                                   " 2>/dev/null";
        int accurateResult = std::system(accurateSeek.c_str());
        (void)accurateResult;
    }
    if (!tmpOk()) {
        std::remove(tmpPath.c_str());
        return false;
    }
    std::remove(outPath.c_str());
    return std::rename(tmpPath.c_str(), outPath.c_str()) == 0;
#endif
}

bool captureWatchFrame(const WatchEntry& entry) {
    if (entry.position <= 5) return false;
    std::string source = entry.localPath;
    if (source.empty() && !entry.pageUrl.empty()) {
        std::string html, err;
        if (!httpGet(entry.pageUrl, html, err)) return false;
        std::vector<std::string> links = extractMp4(html);
        if (links.empty()) return false;
        source = links[0];
    }
    if (source.empty()) return false;
    return captureFrameFromSource(source, entry.position, watchThumbPathForKey(entry.key));
}

std::string formatWatchClock(double seconds) {
    if (seconds < 0) seconds = 0;
    long long total = static_cast<long long>(seconds);
    long long hours = total / 3600;
    long long minutes = (total % 3600) / 60;
    long long secs = total % 60;
    char buffer[32];
    if (hours > 0)
        std::snprintf(buffer, sizeof(buffer), "%lld:%02lld:%02lld", hours, minutes, secs);
    else
        std::snprintf(buffer, sizeof(buffer), "%lld:%02lld", minutes, secs);
    return buffer;
}

// ---------- external player (streaming) ----------

void populateWatchSections(App* a);

gboolean onWatchThumbReady(gpointer p) {
    populateWatchSections(static_cast<App*>(p));
    return G_SOURCE_REMOVE;
}

#ifndef _WIN32
// Acompanha time-pos/duration do mpv via socket IPC e grava no cache a cada ciclo.
void startMpvPositionWatcher(const std::string& socketPath, const std::string& watchKey, App* app) {
    std::thread([socketPath, watchKey, app]() {
        int fd = -1;
        for (int attempt = 0; attempt < 60 && fd < 0; ++attempt) {
            fd = ::socket(AF_UNIX, SOCK_STREAM, 0);
            if (fd < 0) return;
            sockaddr_un addr{};
            addr.sun_family = AF_UNIX;
            std::strncpy(addr.sun_path, socketPath.c_str(), sizeof(addr.sun_path) - 1);
            if (::connect(fd, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) != 0) {
                ::close(fd);
                fd = -1;
                usleep(200000);
            }
        }
        if (fd < 0) return;
        auto sendCommand = [&](const std::string& json) {
            std::string msg = json + "\n";
            ssize_t sent = ::send(fd, msg.data(), msg.size(), 0);
            (void)sent;
        };
        std::string buffer;
        int iteration = 0;
        while (true) {
            ++iteration;
            sendCommand("{\"command\":[\"get_property\",\"time-pos\"],\"request_id\":11}");
            if (iteration % 10 == 1) {
                sendCommand("{\"command\":[\"get_property\",\"duration\"],\"request_id\":12}");
            }
            pollfd pfd{};
            pfd.fd = fd;
            pfd.events = POLLIN;
            int ready = ::poll(&pfd, 1, 2500);
            if (ready < 0) break;
            if (ready == 0) continue;
            char chunk[4096];
            ssize_t count = ::recv(fd, chunk, sizeof(chunk), 0);
            if (count <= 0) break;
            buffer.append(chunk, static_cast<size_t>(count));
            size_t newline = 0;
            while ((newline = buffer.find('\n')) != std::string::npos) {
                std::string line = buffer.substr(0, newline);
                buffer.erase(0, newline + 1);
                size_t dataPos = line.find("\"data\":");
                if (dataPos == std::string::npos) continue;
                double value = std::atof(line.c_str() + dataPos + 7);
                if (line.find("\"request_id\":11") != std::string::npos) {
                    if (value > 0) updateWatchPosition(watchKey, value, 0);
                } else if (line.find("\"request_id\":12") != std::string::npos) {
                    if (value > 0) updateWatchPosition(watchKey, 0, value);
                }
            }
        }
        ::close(fd);
        ::unlink(socketPath.c_str());
        WatchEntry lastEntry;
        if (findWatchEntry(watchKey, lastEntry) && captureWatchFrame(lastEntry) && app) {
            g_idle_add(onWatchThumbReady, app);
        }
    }).detach();
}
#endif

bool spawnPlayerCommand(const char* program, const std::string& target, double startSeconds,
                        const std::string& mpvSocket) {
    gchar* found = g_find_program_in_path(program);
    if (!found) return false;
    g_free(found);
#ifdef _WIN32
    (void)target;
    (void)startSeconds;
    (void)mpvSocket;
    return false;
#else
    std::string startArg;
    std::string socketArg;
    std::vector<gchar*> argvList;
    argvList.push_back(const_cast<gchar*>(program));
    if (std::strcmp(program, "mpv") == 0) {
        if (startSeconds > 5) {
            char buffer[64];
            std::snprintf(buffer, sizeof(buffer), "--start=%.1f", startSeconds);
            startArg = buffer;
            argvList.push_back(const_cast<gchar*>(startArg.c_str()));
        }
        if (!mpvSocket.empty()) {
            socketArg = "--input-ipc-server=" + mpvSocket;
            argvList.push_back(const_cast<gchar*>(socketArg.c_str()));
        }
    } else if (std::strcmp(program, "vlc") == 0 && startSeconds > 5) {
        startArg = "--start-time=" + std::to_string(static_cast<long long>(startSeconds));
        argvList.push_back(const_cast<gchar*>(startArg.c_str()));
    }
    argvList.push_back(const_cast<gchar*>(target.c_str()));
    argvList.push_back(nullptr);
    GError* err = nullptr;
    gboolean spawned = g_spawn_async(nullptr, argvList.data(), nullptr,
                                     static_cast<GSpawnFlags>(G_SPAWN_SEARCH_PATH | G_SPAWN_DO_NOT_REAP_CHILD),
                                     nullptr, nullptr, nullptr, &err);
    if (err) g_error_free(err);
    return spawned != FALSE;
#endif
}

bool spawnInPlayer(const std::string& urlOrPath, double startSeconds = 0,
                   const std::string& watchKey = "", App* app = nullptr) {
#ifdef _WIN32
    (void)startSeconds;
    (void)watchKey;
    (void)app;
    HINSTANCE result = ShellExecuteA(nullptr, "open", urlOrPath.c_str(), nullptr, nullptr, SW_SHOWNORMAL);
    return reinterpret_cast<INT_PTR>(result) > 32;
#else
    std::string mpvSocket;
    gchar* mpvFound = g_find_program_in_path("mpv");
    if (mpvFound) {
        g_free(mpvFound);
        char buffer[128];
        std::snprintf(buffer, sizeof(buffer), "/tmp/saimotv-mpv-%ld-%lld.sock",
                      static_cast<long>(getpid()),
                      static_cast<long long>(std::time(nullptr)));
        mpvSocket = buffer;
    }
    const char* players[] = {"mpv", "vlc", "totem", "gst-play-1.0"};
    for (const char* player : players) {
        if (spawnPlayerCommand(player, urlOrPath, startSeconds, mpvSocket)) {
            if (!watchKey.empty() && !mpvSocket.empty() && std::strcmp(player, "mpv") == 0) {
                startMpvPositionWatcher(mpvSocket, watchKey, app);
            }
            return true;
        }
    }
    return false;
#endif
}

struct StreamJobDone {
    App* app;
    std::string url;
    std::string error;
    std::string title;
    std::string pageUrl;
    std::string type;
    std::string posterUrl;
};

void populateWatchSections(App* a);

gboolean onStreamResolved(gpointer p) {
    auto* done = static_cast<StreamJobDone*>(p);
    App* a = done->app;
    setBusy(a, false);
    if (!done->url.empty()) {
        WatchEntry entry;
        entry.key = done->pageUrl;
        entry.pageUrl = done->pageUrl;
        entry.type = done->type.empty() ? "Filme" : done->type;
        entry.title = done->title;
        entry.posterUrl = done->posterUrl;
        entry.played = true;
        upsertWatchEntry(entry);
        WatchEntry saved;
        double startSeconds = findWatchEntry(done->pageUrl, saved) ? saved.position : 0;
        if (spawnInPlayer(done->url, startSeconds, done->pageUrl, a)) {
            if (startSeconds > 5) {
                std::string streamUrl = done->url;
                std::string thumbPath = watchThumbPathForKey(done->pageUrl);
                std::thread([a, streamUrl, startSeconds, thumbPath]() {
                    if (captureFrameFromSource(streamUrl, startSeconds, thumbPath)) {
                        g_idle_add(onWatchThumbReady, a);
                    }
                }).detach();
            }
            setLabelText(a->statusLabel, "Abrindo no player externo: " + done->title);
            setStatusIcon(a, "✓", false);
        } else {
            setLabelText(a->statusLabel,
                         "Nenhum player encontrado (mpv, vlc, totem, gst-play-1.0). Instale um player para assistir.");
            setStatusIcon(a, "!", true);
        }
        populateWatchSections(a);
    } else {
        setLabelText(a->statusLabel,
                     done->error.empty() ? "Nenhum link MP4 encontrado para assistir." : done->error);
        setStatusIcon(a, "!", true);
    }
    delete done;
    return G_SOURCE_REMOVE;
}

void watchDetailUrl(App* a, const std::string& detailUrl, const std::string& title,
                    const std::string& typeLabel = "", const std::string& posterUrl = "") {
    if (a->busy) return;
    setBusy(a, true);
    setLabelText(a->statusLabel, "Buscando link para assistir: " + title);
    setStatusIcon(a, "…", false);
    std::thread([a, detailUrl, title, typeLabel, posterUrl]() {
        auto* done = new StreamJobDone{a, "", "", title, detailUrl, typeLabel, posterUrl};
        std::string html, err;
        if (!httpGet(detailUrl, html, err)) {
            done->error = "Erro ao abrir a página: " + err;
        } else {
            std::vector<std::string> links = extractMp4(html);
            if (!links.empty()) done->url = links[0];
            else done->error = "Nenhum link MP4 encontrado para assistir.";
        }
        g_idle_add(onStreamResolved, done);
    }).detach();
}

// ---------- hero / cards ----------

void updateSelectedFromItem(App* a, const Item& it) {
    a->selectedTitle = it.title;
    a->selectedType = it.type;
    a->selectedUrl = it.url;
    a->selectedPoster = it.poster;
    a->selectedMeta = it.meta;
}

void updateHero(App* a) {
    if (!a->heroTitleLabel) return;
    if (a->selectedUrl.empty()) {
        gtk_label_set_markup(GTK_LABEL(a->heroTitleLabel),
                             "<span size='xx-large' weight='bold' color='#FFFFFF'>Bem-vindo ao Saimo TV Downloader</span>");
        setLabelText(a->heroMetaLabel, "Pesquise ou navegue pelo catálogo para começar.");
        setLabelText(a->heroSubLabel, "");
        gtk_image_clear(GTK_IMAGE(a->heroImage));
        gtk_widget_set_sensitive(a->heroPosterBtn, FALSE);
        gtk_widget_set_sensitive(a->heroDownloadBtn, FALSE);
        gtk_widget_set_sensitive(a->heroWatchBtn, FALSE);
        return;
    }
    gtk_label_set_markup(
        GTK_LABEL(a->heroTitleLabel),
        ("<span size='xx-large' weight='bold' color='#FFFFFF'>" + escapeMarkup(a->selectedTitle) + "</span>").c_str());
    std::string year = extractYear(a->selectedMeta);
    std::string genrePart;
    size_t dotPos = a->selectedMeta.find("\xc2\xb7");
    if (dotPos != std::string::npos) genrePart = trim(a->selectedMeta.substr(dotPos + 2));
    std::string metaLine;
    if (a->selectedMeta.find("\xe2\x98\x85") != std::string::npos) {
        metaLine = a->selectedMeta;
    } else {
        if (!year.empty()) metaLine = year;
        if (!genrePart.empty()) {
            if (!metaLine.empty()) metaLine += " · ";
            metaLine += genrePart;
        }
        if (metaLine.empty()) metaLine = a->selectedMeta;
    }
    setLabelText(a->heroMetaLabel, metaLine);
    std::string subLine = a->selectedType;
    if (!a->selectedMeta.empty() && a->selectedMeta != metaLine) subLine += " · " + a->selectedMeta;
    setLabelText(a->heroSubLabel, subLine);
    gtk_image_clear(GTK_IMAGE(a->heroImage));
    if (!a->selectedPoster.empty()) {
        requestImageMode(a->heroImage, a->selectedPoster, kImageHeroBackdrop);
    } else if (!a->selectedUrl.empty()) {
        // Itens de busca não trazem pôster: busca na página de detalhe (fila existente).
        requestItemImage(a->heroImage, "", a->selectedUrl, kImageHeroBackdrop);
    }
    gtk_widget_set_sensitive(a->heroPosterBtn, !a->selectedPoster.empty());
    if (!a->busy) {
        gtk_widget_set_sensitive(a->heroDownloadBtn, TRUE);
        gtk_widget_set_sensitive(a->heroWatchBtn, TRUE);
    }
}

void onCardDownloadClicked(GtkButton* btn, gpointer data);
void onCardWatchLocalClicked(GtkButton* btn, gpointer data);
void onEpisodeDownloadClicked(GtkButton* btn, gpointer data);
void onEpisodeWatchClicked(GtkButton* btn, gpointer data);
void onSeasonChanged(GtkComboBox* combo, gpointer data);

void startFilmDownload(App* a, const Item& item);
void startEpisodeDownload(App* a, int episodeIndex);
void openSeries(App* a, const Item& item);

GtkWidget* makeStateBadge(bool downloaded) {
    GtkWidget* badge = gtk_label_new(downloaded ? "✓" : "⬇");
    addClass(badge, downloaded ? "state-done" : "state-download");
    gtk_widget_set_size_request(badge, 26, 26);
    gtk_widget_set_halign(badge, GTK_ALIGN_END);
    gtk_widget_set_valign(badge, GTK_ALIGN_START);
    gtk_widget_set_margin_top(badge, 8);
    gtk_widget_set_margin_end(badge, 8);
    return badge;
}

GtkWidget* makeTypeBadge(const std::string& typeLabel) {
    GtkWidget* badge = gtk_label_new(typeLabel.c_str());
    addClass(badge, "type-badge");
    gtk_widget_set_halign(badge, GTK_ALIGN_START);
    gtk_widget_set_valign(badge, GTK_ALIGN_START);
    gtk_widget_set_margin_top(badge, 8);
    gtk_widget_set_margin_start(badge, 8);
    return badge;
}

GtkWidget* makeCardDownloadButton(int index) {
    GtkWidget* btn = gtk_button_new_with_label("⬇ Baixar");
    addClass(btn, "btn-primary");
    addClass(btn, "btn-card");
    gtk_widget_set_halign(btn, GTK_ALIGN_END);
    gtk_widget_set_valign(btn, GTK_ALIGN_END);
    gtk_widget_set_margin_end(btn, 8);
    gtk_widget_set_margin_bottom(btn, 8);
    g_object_set_data(G_OBJECT(btn), "item-index", GINT_TO_POINTER(index));
    return btn;
}

GtkWidget* makePosterCard(App* a, const Item& it, int index) {
    GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(card, kCardImageW + 10, -1);
    addClass(card, "poster-card-box");

    GtkWidget* overlay = gtk_overlay_new();
    gtk_widget_set_size_request(overlay, kCardImageW, kCardImageH);
    GtkWidget* image = gtk_image_new();
    addClass(image, "card-image");
    gtk_widget_set_size_request(image, kCardImageW, kCardImageH);
    gtk_container_add(GTK_CONTAINER(overlay), image);
    g_object_set_data(G_OBJECT(card), "poster-image", image);

    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), makeTypeBadge(it.type));
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), makeStateBadge(false));

    GtkWidget* progressBar = gtk_progress_bar_new();
    addClass(progressBar, "card-progress");
    gtk_widget_set_size_request(progressBar, -1, 4);
    gtk_widget_set_halign(progressBar, GTK_ALIGN_FILL);
    gtk_widget_set_valign(progressBar, GTK_ALIGN_END);
    gtk_widget_set_no_show_all(progressBar, TRUE);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), progressBar);
    a->cardProgressByUrl[it.url] = progressBar;

    GtkWidget* downloadButton = makeCardDownloadButton(index);
    g_signal_connect(downloadButton, "clicked", G_CALLBACK(onCardDownloadClicked), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), downloadButton);

    gtk_box_pack_start(GTK_BOX(card), overlay, FALSE, FALSE, 0);

    GtkWidget* title = gtk_label_new(it.title.c_str());
    addClass(title, "card-title");
    gtk_label_set_max_width_chars(GTK_LABEL(title), 22);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_pack_start(GTK_BOX(card), title, FALSE, FALSE, 0);

    std::string subtitle = it.meta.empty() ? it.type : (it.meta + " · " + it.type);
    GtkWidget* subtitleLabel = gtk_label_new(subtitle.c_str());
    addClass(subtitleLabel, "card-subtitle");
    gtk_label_set_max_width_chars(GTK_LABEL(subtitleLabel), 22);
    gtk_label_set_ellipsize(GTK_LABEL(subtitleLabel), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(subtitleLabel), 0.0f);
    gtk_box_pack_start(GTK_BOX(card), subtitleLabel, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(card), "item-index", GINT_TO_POINTER(index));
    return card;
}

void populateGrid(App* a) {
    clearDetailQueue();
    clearImageQueue();
    clearContainer(a->flowBox);
    a->cardProgressByUrl.clear();
    for (int i = 0; i < static_cast<int>(a->items.size()); ++i) {
        const Item& it = a->items[static_cast<size_t>(i)];
        GtkWidget* card = makePosterCard(a, it, i);
        gtk_flow_box_insert(GTK_FLOW_BOX(a->flowBox), card, -1);
        // Os handlers leem o índice do GtkFlowBoxChild (invólucro), não do box interno.
        GtkFlowBoxChild* child = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(a->flowBox), i);
        if (child) g_object_set_data(G_OBJECT(child), "item-index", GINT_TO_POINTER(i));
        GtkWidget* img = GTK_WIDGET(g_object_get_data(G_OBJECT(card), "poster-image"));
        requestItemImage(img, it.poster, it.url, kImageCardPoster);
    }
    gtk_widget_show_all(a->flowBox);
    if (!a->items.empty()) {
        GtkFlowBoxChild* first = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(a->flowBox), 0);
        if (first) gtk_flow_box_select_child(GTK_FLOW_BOX(a->flowBox), first);
    }
}

bool playLocalPath(App* a, const std::string& path) {
    std::string title = infoTitleForLocalFile(path);
    if (title.empty()) title = stripExtension(baseName(path));
    WatchEntry entry;
    entry.key = watchKeyFor("", path);
    entry.localPath = path;
    entry.title = title;
    entry.type = "Filme";
    entry.played = true;
    upsertWatchEntry(entry);
    WatchEntry saved;
    double startSeconds = findWatchEntry(entry.key, saved) ? saved.position : 0;
    bool ok = spawnInPlayer(path, startSeconds, entry.key, a);
    if (ok && startSeconds > 5) {
        std::string thumbPath = watchThumbPathForKey(entry.key);
        std::thread([a, path, startSeconds, thumbPath]() {
            if (captureFrameFromSource(path, startSeconds, thumbPath)) {
                g_idle_add(onWatchThumbReady, a);
            }
        }).detach();
    }
    if (ok) {
        setLabelText(a->statusLabel, "Abrindo no player externo: " + baseName(path));
        setStatusIcon(a, "✓", false);
    } else {
        setLabelText(a->statusLabel,
                     "Nenhum player encontrado (mpv, vlc, totem, gst-play-1.0). Instale um player para assistir.");
        setStatusIcon(a, "!", true);
    }
    populateWatchSections(a);
    return ok;
}

void updateDetailListButtons(App* a) {
    if (!a->detailFavBtn || !a->detailLaterBtn || !a->inSeriesPage) return;
    WatchEntry entry;
    bool found = findWatchEntry(a->currentSeries.url, entry);
    gtk_button_set_label(GTK_BUTTON(a->detailFavBtn),
                         found && entry.favorite ? "★ Favoritado" : "☆ Favoritar");
    gtk_button_set_label(GTK_BUTTON(a->detailLaterBtn),
                         found && entry.watchLater ? "✓ Na lista" : "+ Assistir mais tarde");
}

void onWatchPlayClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->busy) return;
    const gchar* key = static_cast<const gchar*>(g_object_get_data(G_OBJECT(btn), "watch-key"));
    if (!key || !*key) return;
    WatchEntry entry;
    if (!findWatchEntry(key, entry)) return;
    if (!entry.localPath.empty() && fileSizeOf(entry.localPath) >= 0) {
        playLocalPath(a, entry.localPath);
        return;
    }
    if (!entry.pageUrl.empty()) watchDetailUrl(a, entry.pageUrl, entry.title, entry.type, entry.posterUrl);
}

void onWatchDetailClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->busy) return;
    const gchar* key = static_cast<const gchar*>(g_object_get_data(G_OBJECT(btn), "watch-key"));
    if (!key || !*key) return;
    WatchEntry entry;
    if (!findWatchEntry(key, entry)) return;
    if (entry.pageUrl.empty()) {
        if (!entry.localPath.empty()) playLocalPath(a, entry.localPath);
        return;
    }
    Item item;
    item.title = entry.title;
    item.type = entry.type.empty() ? "Filme" : entry.type;
    item.url = entry.pageUrl;
    item.poster = entry.posterUrl;
    openSeries(a, item);
}

void onWatchRemoveClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    const gchar* keyChar = static_cast<const gchar*>(g_object_get_data(G_OBJECT(btn), "watch-key"));
    if (!keyChar || !*keyChar) return;
    std::string key = keyChar;
    int section = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "watch-section"));
    if (section == 0) {
        removeFromContinueWatching(key);
    } else {
        setWatchFlag(key, section == 1, false, WatchEntry{});
    }
    populateWatchSections(a);
    updateDetailListButtons(a);
    setLabelText(a->statusLabel, "Removido da lista.");
    setStatusIcon(a, "✓", false);
}

GtkWidget* makeWatchCard(App* a, const WatchEntry& entry, int section) {
    GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(card, kCardImageW + 10, -1);
    gtk_widget_set_halign(card, GTK_ALIGN_START);
    gtk_widget_set_valign(card, GTK_ALIGN_START);
    gtk_widget_set_hexpand(card, FALSE);
    GtkWidget* overlay = gtk_overlay_new();
    gtk_widget_set_size_request(overlay, kCardImageW, kCardImageH);
    gtk_widget_set_halign(overlay, GTK_ALIGN_START);
    GtkWidget* image = gtk_image_new();
    addClass(image, "card-image");
    gtk_widget_set_size_request(image, kCardImageW, kCardImageH);
    gtk_widget_set_halign(image, GTK_ALIGN_FILL);
    gtk_widget_set_valign(image, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(image, TRUE);
    gtk_widget_set_vexpand(image, TRUE);
    gtk_container_add(GTK_CONTAINER(overlay), image);
    if (!entry.posterUrl.empty()) {
        requestImageMode(image, entry.posterUrl, kImageCardPoster);
    } else if (!entry.localPath.empty()) {
        std::string posterPath = localPosterForFile(entry.localPath);
        if (!posterPath.empty()) setLocalImage(image, posterPath, kImageCardPoster);
    }
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), makeTypeBadge(entry.type.empty() ? "Filme" : entry.type));

    if (section == 0 && entry.duration > 1) {
        GtkWidget* progressBar = gtk_progress_bar_new();
        addClass(progressBar, "card-progress");
        gtk_widget_set_size_request(progressBar, -1, 4);
        gtk_widget_set_halign(progressBar, GTK_ALIGN_FILL);
        gtk_widget_set_valign(progressBar, GTK_ALIGN_END);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progressBar),
                                      entry.position / entry.duration);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), progressBar);
    }

    GtkWidget* removeBtn = gtk_button_new_with_label("✕");
    addClass(removeBtn, "btn-dark");
    addClass(removeBtn, "btn-card");
    gtk_widget_set_halign(removeBtn, GTK_ALIGN_END);
    gtk_widget_set_valign(removeBtn, GTK_ALIGN_START);
    gtk_widget_set_margin_end(removeBtn, 8);
    gtk_widget_set_margin_top(removeBtn, 8);
    g_object_set_data_full(G_OBJECT(removeBtn), "watch-key", g_strdup(entry.key.c_str()), g_free);
    g_object_set_data(G_OBJECT(removeBtn), "watch-section", GINT_TO_POINTER(section));
    g_signal_connect(removeBtn, "clicked", G_CALLBACK(onWatchRemoveClicked), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), removeBtn);

    GtkWidget* actionBtn = gtk_button_new_with_label(section == 0 ? "▶ Continuar" : "Detalhes");
    addClass(actionBtn, "btn-primary");
    addClass(actionBtn, "btn-card");
    gtk_widget_set_halign(actionBtn, GTK_ALIGN_END);
    gtk_widget_set_valign(actionBtn, GTK_ALIGN_END);
    gtk_widget_set_margin_end(actionBtn, 8);
    gtk_widget_set_margin_bottom(actionBtn, 8);
    g_object_set_data_full(G_OBJECT(actionBtn), "watch-key", g_strdup(entry.key.c_str()), g_free);
    g_signal_connect(actionBtn, "clicked",
                     G_CALLBACK(section == 0 ? onWatchPlayClicked : onWatchDetailClicked), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), actionBtn);

    gtk_box_pack_start(GTK_BOX(card), overlay, FALSE, FALSE, 0);
    GtkWidget* title = gtk_label_new(entry.title.c_str());
    addClass(title, "card-title");
    gtk_label_set_max_width_chars(GTK_LABEL(title), 22);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_pack_start(GTK_BOX(card), title, FALSE, FALSE, 0);

    std::string subtitle;
    if (section == 0) {
        if (entry.duration > 1 && entry.position > 0) {
            subtitle = "Parou em " + formatWatchClock(entry.position) + " · faltam " +
                       formatWatchClock(entry.duration - entry.position);
        } else {
            subtitle = "Assistido recentemente";
        }
    } else {
        subtitle = entry.type;
    }
    GtkWidget* subtitleLabel = gtk_label_new(subtitle.c_str());
    addClass(subtitleLabel, "card-subtitle");
    gtk_label_set_max_width_chars(GTK_LABEL(subtitleLabel), 26);
    gtk_label_set_ellipsize(GTK_LABEL(subtitleLabel), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(subtitleLabel), 0.0f);
    gtk_box_pack_start(GTK_BOX(card), subtitleLabel, FALSE, FALSE, 0);
    return card;
}

GtkWidget* makeContinueCard(App* a, const WatchEntry& entry) {
    GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_widget_set_size_request(card, 330, -1);
    gtk_widget_set_halign(card, GTK_ALIGN_START);
    gtk_widget_set_hexpand(card, FALSE);

    GtkWidget* overlay = gtk_overlay_new();
    gtk_widget_set_size_request(overlay, 320, 180);
    gtk_widget_set_halign(overlay, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(card), overlay, FALSE, FALSE, 0);

    GtkWidget* image = gtk_image_new();
    addClass(image, "card-image");
    gtk_widget_set_size_request(image, 320, 180);
    gtk_widget_set_halign(image, GTK_ALIGN_FILL);
    gtk_widget_set_valign(image, GTK_ALIGN_FILL);
    gtk_widget_set_hexpand(image, TRUE);
    gtk_widget_set_vexpand(image, TRUE);
    gtk_container_add(GTK_CONTAINER(overlay), image);
    std::string thumbPath = watchThumbPathForKey(entry.key);
    if (fileSizeOf(thumbPath) > 1024) {
        setLocalImage(image, thumbPath, kImageThumbWide);
    } else if (!entry.posterUrl.empty()) {
        requestImageMode(image, entry.posterUrl, kImageCardLandscape);
    } else if (!entry.localPath.empty()) {
        std::string posterPath = localPosterForFile(entry.localPath);
        if (!posterPath.empty()) setLocalImage(image, posterPath, kImageCardLandscape);
    }
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), makeTypeBadge(entry.type.empty() ? "Filme" : entry.type));

    GtkWidget* removeBtn = gtk_button_new_with_label("✕");
    addClass(removeBtn, "btn-dark");
    addClass(removeBtn, "btn-card");
    gtk_widget_set_halign(removeBtn, GTK_ALIGN_END);
    gtk_widget_set_valign(removeBtn, GTK_ALIGN_START);
    gtk_widget_set_margin_end(removeBtn, 8);
    gtk_widget_set_margin_top(removeBtn, 8);
    g_object_set_data_full(G_OBJECT(removeBtn), "watch-key", g_strdup(entry.key.c_str()), g_free);
    g_object_set_data(G_OBJECT(removeBtn), "watch-section", GINT_TO_POINTER(0));
    g_signal_connect(removeBtn, "clicked", G_CALLBACK(onWatchRemoveClicked), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), removeBtn);

    GtkWidget* playBtn = gtk_button_new_with_label("▶");
    addClass(playBtn, "trailer-play");
    gtk_widget_set_halign(playBtn, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(playBtn, GTK_ALIGN_CENTER);
    g_object_set_data_full(G_OBJECT(playBtn), "watch-key", g_strdup(entry.key.c_str()), g_free);
    g_signal_connect(playBtn, "clicked", G_CALLBACK(onWatchPlayClicked), a);
    gtk_overlay_add_overlay(GTK_OVERLAY(overlay), playBtn);

    if (entry.duration > 1) {
        GtkWidget* progressBar = gtk_progress_bar_new();
        addClass(progressBar, "card-progress");
        gtk_widget_set_size_request(progressBar, -1, 4);
        gtk_widget_set_halign(progressBar, GTK_ALIGN_FILL);
        gtk_widget_set_valign(progressBar, GTK_ALIGN_END);
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(progressBar), entry.position / entry.duration);
        gtk_overlay_add_overlay(GTK_OVERLAY(overlay), progressBar);
    }

    GtkWidget* title = gtk_label_new(entry.title.c_str());
    addClass(title, "card-title");
    gtk_label_set_max_width_chars(GTK_LABEL(title), 34);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
    gtk_box_pack_start(GTK_BOX(card), title, FALSE, FALSE, 0);

    std::string subtitle = entry.duration > 1 && entry.position > 0
                                 ? "Parou em " + formatWatchClock(entry.position) + " · faltam " +
                                       formatWatchClock(entry.duration - entry.position)
                                 : "Assistido recentemente";
    GtkWidget* subtitleLabel = gtk_label_new(subtitle.c_str());
    addClass(subtitleLabel, "card-subtitle");
    gtk_label_set_max_width_chars(GTK_LABEL(subtitleLabel), 40);
    gtk_label_set_ellipsize(GTK_LABEL(subtitleLabel), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(subtitleLabel), 0.0f);
    gtk_box_pack_start(GTK_BOX(card), subtitleLabel, FALSE, FALSE, 0);
    return card;
}

void populateWatchSections(App* a) {
    if (!a->continueFlowBox) return;
    std::vector<WatchEntry> entries = loadWatchStore();
    auto fillSection = [&](GtkWidget* flow, GtkWidget* title, GtkWidget* emptyLabel, int section,
                           const std::function<bool(const WatchEntry&)>& predicate) {
        if (!flow) return;
        clearContainer(flow);
        int shown = 0;
        for (const WatchEntry& entry : entries) {
            if (shown >= 8 || !predicate(entry)) continue;
            GtkWidget* card =
                section == 0 ? makeContinueCard(a, entry) : makeWatchCard(a, entry, section);
            gtk_flow_box_insert(GTK_FLOW_BOX(flow), card, -1);
            ++shown;
        }
        gtk_widget_show_all(flow);
        if (emptyLabel) {
            gtk_widget_set_visible(emptyLabel, shown == 0);
            gtk_widget_set_visible(flow, TRUE);
        } else {
            if (title) gtk_widget_set_visible(title, shown > 0);
            gtk_widget_set_visible(flow, shown > 0);
        }
    };
    fillSection(a->continueFlowBox, a->continueSectionTitle, nullptr, 0,
                [](const WatchEntry& e) { return e.played; });
    fillSection(a->favoritesFlowBox, nullptr, a->favoritesEmptyLabel, 1,
                [](const WatchEntry& e) { return e.favorite; });
    fillSection(a->watchLaterFlowBox, nullptr, a->watchLaterEmptyLabel, 2,
                [](const WatchEntry& e) { return e.watchLater; });
}

void fillListStore(App* a, const std::vector<Item>& items) {
    gtk_list_store_clear(a->listStore);
    a->items = items;
    for (const auto& it : items) {
        GtkTreeIter iter;
        gtk_list_store_append(a->listStore, &iter);
        gtk_list_store_set(a->listStore, &iter, 0, it.title.c_str(), 1, it.meta.c_str(),
                           2, it.type.c_str(), 3, it.url.c_str(), -1);
    }
    populateGrid(a);
    populateWatchSections(a);
    if (!items.empty()) {
        updateSelectedFromItem(a, items[0]);
        GtkTreePath* path = gtk_tree_path_new_first();
        gtk_tree_selection_select_path(gtk_tree_view_get_selection(GTK_TREE_VIEW(a->listView)), path);
        gtk_tree_path_free(path);
    } else {
        a->selectedTitle.clear();
        a->selectedType.clear();
        a->selectedUrl.clear();
        a->selectedPoster.clear();
        a->selectedMeta.clear();
    }
    updateHero(a);
}

// ---------- series page ----------

std::string buildDetailMetaLine(const DetailMetadata& metadata, int seasonCount, int episodeCount) {
    std::vector<std::string> parts;
    size_t starPos = metadata.metaRaw.find("★");
    if (starPos != std::string::npos) parts.push_back(trim(metadata.metaRaw.substr(starPos)));
    if (!metadata.year.empty()) parts.push_back(metadata.year);
    if (seasonCount > 0) {
        parts.push_back(std::to_string(seasonCount) +
                        (seasonCount == 1 ? " Temporada" : " Temporadas"));
    }
    if (!metadata.genres.empty()) {
        std::string genres;
        for (size_t i = 0; i < metadata.genres.size(); ++i) {
            if (i) genres += ", ";
            genres += metadata.genres[i];
        }
        parts.push_back(genres);
    }
    if (episodeCount > 0) {
        parts.push_back(std::to_string(episodeCount) +
                        (episodeCount == 1 ? " Episódio" : " Episódios"));
    }
    std::string line;
    for (size_t i = 0; i < parts.size(); ++i) {
        if (i) line += " · ";
        line += parts[i];
    }
    return line.empty() ? metadata.metaRaw : line;
}

void populateEpisodesForSeason(App* a, int season) {
    clearContainer(a->episodesList);
    if (a->episodesTitleLabel) {
        setLabelText(a->episodesTitleLabel,
                     "Episódios (Temporada " + std::to_string(season) + ")");
    }
    bool any = false;
    for (int i = 0; i < static_cast<int>(a->seriesEpisodes.size()); ++i) {
        const Episode& ep = a->seriesEpisodes[static_cast<size_t>(i)];
        if (ep.season != season) continue;
        any = true;
        GtkWidget* row = gtk_list_box_row_new();
        addClass(row, "episode-row");
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
        gtk_container_set_border_width(GTK_CONTAINER(box), 6);

        GtkWidget* thumb = gtk_image_new();
        addClass(thumb, "card-image");
        gtk_widget_set_size_request(thumb, 120, 68);
        setImagePlaceholder(thumb);
        gtk_box_pack_start(GTK_BOX(box), thumb, FALSE, FALSE, 0);
        if (!a->seriesPosterUrl.empty())
            requestImageMode(thumb, a->seriesPosterUrl, kImageThumbSmall);

        GtkWidget* textBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 2);
        gtk_widget_set_hexpand(textBox, TRUE);
        GtkWidget* title = gtk_label_new(ep.label.c_str());
        addClass(title, "card-title");
        gtk_label_set_xalign(GTK_LABEL(title), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
        gtk_box_pack_start(GTK_BOX(textBox), title, FALSE, FALSE, 0);
        if (!a->seriesMetadata.synopsis.empty()) {
            GtkWidget* synopsis = gtk_label_new(a->seriesMetadata.synopsis.c_str());
            addClass(synopsis, "card-subtitle");
            gtk_label_set_line_wrap(GTK_LABEL(synopsis), TRUE);
            gtk_label_set_lines(GTK_LABEL(synopsis), 2);
            gtk_label_set_ellipsize(GTK_LABEL(synopsis), PANGO_ELLIPSIZE_END);
            gtk_label_set_xalign(GTK_LABEL(synopsis), 0.0f);
            gtk_box_pack_start(GTK_BOX(textBox), synopsis, FALSE, FALSE, 0);
        }
        std::string metaLine = ep.version.empty() ? "" : ep.version;
        WatchEntry watched;
        if (findWatchEntry(ep.url, watched) && watched.position > 0) {
            if (!metaLine.empty()) metaLine += " · ";
            metaLine += "Parou em " + formatWatchClock(watched.position);
        }
        if (!metaLine.empty()) {
            GtkWidget* meta = gtk_label_new(metaLine.c_str());
            addClass(meta, "dim-label");
            gtk_label_set_xalign(GTK_LABEL(meta), 0.0f);
            gtk_box_pack_start(GTK_BOX(textBox), meta, FALSE, FALSE, 0);
        }
        gtk_box_pack_start(GTK_BOX(box), textBox, TRUE, TRUE, 0);

        GtkWidget* btn = gtk_button_new_with_label("⬇ Baixar");
        addClass(btn, "btn-primary");
        addClass(btn, "btn-card");
        gtk_widget_set_valign(btn, GTK_ALIGN_CENTER);
        g_object_set_data(G_OBJECT(btn), "ep-index", GINT_TO_POINTER(i));
        g_signal_connect(btn, "clicked", G_CALLBACK(onEpisodeDownloadClicked), a);
        gtk_box_pack_end(GTK_BOX(box), btn, FALSE, FALSE, 0);
        GtkWidget* watchBtn = gtk_button_new_with_label("▶ Assistir");
        addClass(watchBtn, "btn-dark");
        addClass(watchBtn, "btn-card");
        gtk_widget_set_valign(watchBtn, GTK_ALIGN_CENTER);
        g_object_set_data(G_OBJECT(watchBtn), "ep-index", GINT_TO_POINTER(i));
        g_signal_connect(watchBtn, "clicked", G_CALLBACK(onEpisodeWatchClicked), a);
        gtk_box_pack_end(GTK_BOX(box), watchBtn, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(row), box);
        gtk_container_add(GTK_CONTAINER(a->episodesList), row);
    }
    if (!any) {
        GtkWidget* row = gtk_list_box_row_new();
        GtkWidget* label = gtk_label_new("Nenhum episódio nesta temporada.");
        gtk_widget_set_sensitive(row, FALSE);
        gtk_container_add(GTK_CONTAINER(row), label);
        gtk_container_add(GTK_CONTAINER(a->episodesList), row);
    }
    gtk_widget_show_all(a->episodesList);
}

void openSeries(App* a, const Item& item) {
    if (a->busy) return;
    a->inSeriesPage = true;
    a->currentSeries = item;
    a->seriesTitle = item.title;
    a->seriesMeta = item.meta;
    a->seriesPosterUrl = item.poster;
    a->seriesMetadata = DetailMetadata{};
    a->seriesMetadata.title = item.title;
    a->seriesMetadata.metaRaw = item.meta;
    a->seriesMetadata.posterUrl = item.poster;
    a->seriesEpisodes.clear();
    a->seasons.clear();
    a->updatingSeasons = true;
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(a->seasonCombo));
    a->updatingSeasons = false;
    clearContainer(a->episodesList);

    gtk_label_set_markup(GTK_LABEL(a->seriesTitleLabel),
                         ("<span size='x-large' weight='bold' color='#FFFFFF'>" + escapeMarkup(item.title) + "</span>").c_str());
    setLabelText(a->seriesMetaLabel, item.meta);
    setLabelText(a->seriesSynopsisLabel, "");
    setLabelText(a->seriesBreadcrumbLabel,
                 std::string("Home / ") + (item.type == "Série" ? "Séries" : "Filmes") + " / " +
                     item.title);
    if (a->seriesTypeBadge) gtk_label_set_text(GTK_LABEL(a->seriesTypeBadge), item.type.c_str());
    if (a->fichaLabel) setLabelText(a->fichaLabel, "");
    if (a->seriesCastBox) clearContainer(a->seriesCastBox);
    if (a->trailerImage) setImagePlaceholder(a->trailerImage);
    if (a->detailDownloadBtn) {
        gtk_button_set_label(GTK_BUTTON(a->detailDownloadBtn),
                             item.type == "Série" ? "⬇ Baixar temporada" : "⬇ Baixar");
    }
    updateDetailListButtons(a);
    setImagePlaceholder(a->seriesPoster);
    if (!item.poster.empty()) requestImageMode(a->seriesPoster, item.poster, kImagePortraitBig);

    showMainPage(a, "series");
    setLabelText(a->statusLabel, "Carregando detalhes...");
    setStatusIcon(a, "…", false);

    startTask(a, TaskKind::Series, "", [item](Task& task) {
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.status = "Carregando detalhes...";
        }
        std::string html, err;
        if (!httpGet(item.url, html, err)) {
            std::lock_guard<std::mutex> lock(task.m);
            task.message = "Erro ao carregar detalhes: " + err;
            return;
        }
        std::string href = lastPathSegment(item.url);
        auto eps = parseEpisodes(html, href);
        DetailMetadata metadata = parseDetailMetadata(html, item.title);
        std::vector<std::pair<std::string, std::string>> castPhotos;
        if (item.type == "Série") castPhotos = fetchTvMazeCastPhotos(metadata.title);
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = true;
        task.episodes = std::move(eps);
        task.poster = metadata.posterUrl;
        task.detailTitle = metadata.title;
        task.detailMeta = metadata.metaRaw;
        task.metadata = metadata;
        task.castPhotos = std::move(castPhotos);
    });
}

// ---------- paths for downloads ----------

std::string filmOutPath(App* a, const std::string& title) {
    std::string fileName = sanitizeFileName(title) + ".mp4";
    if (a->settings.createSubfolders)
        return joinPath(joinPath(a->settings.downloadFolder, sanitizeFileName(title)), fileName);
    return joinPath(a->settings.downloadFolder, fileName);
}

std::string episodeFileName(const std::string& seriesTitle, const Episode& ep) {
    std::string label = "T" + std::to_string(ep.season) + " E" + std::to_string(ep.number);
    if (!ep.version.empty()) label += " (" + ep.version + ")";
    return sanitizeFileName(seriesTitle + " - " + label) + ".mp4";
}

std::string episodeOutPath(App* a, const std::string& seriesTitle, const Episode& ep) {
    std::string fileName = episodeFileName(seriesTitle, ep);
    if (a->settings.createSubfolders) {
        std::string seasonFolder = "Temporada " + std::to_string(ep.season);
        return joinPath(joinPath(joinPath(a->settings.downloadFolder, sanitizeFileName(seriesTitle)),
                                 seasonFolder),
                        fileName);
    }
    return joinPath(a->settings.downloadFolder, fileName);
}

std::string seriesInfoDirectory(App* a, const std::string& seriesTitle) {
    if (a->settings.createSubfolders)
        return joinPath(a->settings.downloadFolder, sanitizeFileName(seriesTitle));
    return a->settings.downloadFolder;
}

void startFilmDownload(App* a, const Item& item) {
    if (a->busy) return;
    std::string outPath = filmOutPath(a, item.title);
    makeDirs(dirName(outPath));
    showMainPage(a, a->inSeriesPage ? "series" : "home");
    startTask(a, TaskKind::Download, item.url, [item, outPath](Task& task) {
        runFilmDownload(task, item, outPath);
    });
}

void startEpisodeDownload(App* a, int episodeIndex) {
    if (a->busy) return;
    if (episodeIndex < 0 || episodeIndex >= static_cast<int>(a->seriesEpisodes.size())) return;
    Episode ep = a->seriesEpisodes[static_cast<size_t>(episodeIndex)];
    std::string outPath = episodeOutPath(a, a->seriesTitle, ep);
    makeDirs(dirName(outPath));
    std::string infoDirectory = seriesInfoDirectory(a, a->seriesTitle);
    DetailMetadata metadata = a->seriesMetadata;
    std::vector<Episode> allEpisodes = a->seriesEpisodes;
    std::string seriesTitle = a->seriesTitle;
    std::string seriesUrl = a->currentSeries.url;
    std::string posterHint = a->seriesPosterUrl;
    startTask(a, TaskKind::Download, ep.url,
              [seriesTitle, seriesUrl, ep, outPath, infoDirectory, metadata, allEpisodes,
               posterHint](Task& task) {
                  runEpisodeDownload(task, seriesTitle, seriesUrl, ep, outPath, infoDirectory, metadata,
                                     allEpisodes, posterHint);
              });
}

// ---------- navigation / catalog actions ----------

void onHomeNavClicked(App* a) {
    a->inSeriesPage = false;
    showMainPage(a, "home");
    setStatusIcon(a, "✓", false);
    if (a->statusLabel) {
        std::string current = gtk_label_get_text(GTK_LABEL(a->statusLabel));
        if (current.empty() || current == "Pronto") setLabelText(a->statusLabel, "Pronto");
    }
}

void refreshLibrary(App* a) {
    if (!a->libraryList) return;
    setLabelText(a->libraryFolderLabel, a->settings.downloadFolder);
    clearContainer(a->libraryList);
    std::vector<LocalEntry> entries = scanLocalLibrary(a->settings.downloadFolder);
    if (entries.empty()) {
        GtkWidget* row = gtk_list_box_row_new();
        GtkWidget* label = gtk_label_new("Nenhum arquivo .mp4 ou .part nesta pasta.");
        addClass(label, "dim-label");
        gtk_container_add(GTK_CONTAINER(row), label);
        gtk_container_add(GTK_CONTAINER(a->libraryList), row);
    }
    for (const LocalEntry& entry : entries) {
        GtkWidget* row = gtk_list_box_row_new();
        addClass(row, "episode-row");
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_container_set_border_width(GTK_CONTAINER(box), 6);
        std::string text = entry.title + "  ·  " +
                           (entry.isPart ? "Parcial (.part)" : "Baixado") + "  ·  " +
                           formatSize(static_cast<double>(entry.size));
        GtkWidget* label = gtk_label_new(text.c_str());
        addClass(label, "card-title");
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_label_set_ellipsize(GTK_LABEL(label), PANGO_ELLIPSIZE_END);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_box_pack_start(GTK_BOX(box), label, TRUE, TRUE, 0);
        GtkWidget* pathLabel = gtk_label_new(entry.path.c_str());
        addClass(pathLabel, "dim-label");
        gtk_label_set_xalign(GTK_LABEL(pathLabel), 0.0f);
        gtk_box_pack_start(GTK_BOX(box), pathLabel, FALSE, FALSE, 0);
        if (!entry.isPart) {
            GtkWidget* btn = gtk_button_new_with_label("▶ Assistir");
            addClass(btn, "btn-primary");
            g_object_set_data_full(G_OBJECT(btn), "local-path", g_strdup(entry.path.c_str()), g_free);
            g_signal_connect(btn, "clicked", G_CALLBACK(onCardWatchLocalClicked), a);
            gtk_box_pack_end(GTK_BOX(box), btn, FALSE, FALSE, 0);
        }
        gtk_container_add(GTK_CONTAINER(row), box);
        gtk_container_add(GTK_CONTAINER(a->libraryList), row);
    }
    gtk_widget_show_all(a->libraryList);
    populateWatchSections(a);
}

void onDownloadsNavClicked(App* a) { showMainPage(a, "downloads"); }

void onLibraryNavClicked(App* a) {
    showMainPage(a, "library");
    refreshLibrary(a);
}

void onSettingsNavClicked(App* a) { showMainPage(a, "settings"); }

void onFavoritesNavClicked(App* a) {
    showMainPage(a, "favorites");
    populateWatchSections(a);
}

void onWatchLaterNavClicked(App* a) {
    showMainPage(a, "watchlater");
    populateWatchSections(a);
}

void applySettingsFromUi(App* a, bool showConfirmation) {
    const gchar* folderText = gtk_entry_get_text(GTK_ENTRY(a->settingsFolderEntry));
    std::string folder = trim(folderText ? folderText : "");
    if (folder.empty()) folder = defaultDownloadFolder();
    a->settings.downloadFolder = folder;
    a->settings.createSubfolders =
        gtk_toggle_button_get_active(GTK_TOGGLE_BUTTON(a->settingsSubfoldersCheck)) != FALSE;
    makeDirs(a->settings.downloadFolder);
    saveSettings(a->settings);
    gtk_entry_set_text(GTK_ENTRY(a->settingsFolderEntry), a->settings.downloadFolder.c_str());
    if (showConfirmation) setLabelText(a->settingsStatusLabel, "Configurações salvas.");
    refreshLibrary(a);
}

void onSettingsFolderActivate(App* a) { applySettingsFromUi(a, true); }

void onSettingsSubfoldersToggled(App* a) { applySettingsFromUi(a, true); }

void onSettingsSelectFolderClicked(App* a) {
    GtkWidget* dlg = gtk_file_chooser_dialog_new(
        "Escolher pasta de download", GTK_WINDOW(a->window), GTK_FILE_CHOOSER_ACTION_SELECT_FOLDER,
        "_Cancelar", GTK_RESPONSE_CANCEL, "_Selecionar", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), a->settings.downloadFolder.c_str());
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char* folder = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        if (folder && *folder) {
            gtk_entry_set_text(GTK_ENTRY(a->settingsFolderEntry), folder);
            applySettingsFromUi(a, true);
        }
        g_free(folder);
    }
    gtk_widget_destroy(dlg);
}

void updateTabButtons(App* a) {
    for (int i = 0; i < 4; ++i) {
        if (!a->tabButtons[i]) continue;
        bool active = (i == a->tab) || (i == 3 && std::string(gtk_stack_get_visible_child_name(GTK_STACK(a->mainStack)) ? gtk_stack_get_visible_child_name(GTK_STACK(a->mainStack)) : "") == "library");
        if (active) addClass(a->tabButtons[i], "pill-active");
        else removeClass(a->tabButtons[i], "pill-active");
    }
}

void refreshListing(App* a) {
    if (a->busy) return;
    a->modeSearch = false;
    a->inSeriesPage = false;
    showMainPage(a, "home");
    int page = a->page;
    int tab = a->tab;
    std::string label = tab == 0 ? "Todos" : (tab == 1 ? "Filmes" : "Séries");
    label += " - página " + std::to_string(page);
    setLabelText(a->pageLabel, label);
    startTask(a, TaskKind::List, "", [tab, page](Task& task) {
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.status = "Carregando lista...";
        }
        ListResult r = tab == 0 ? fetchListingAll(page) : fetchListing(tab == 1 ? 0 : 1, page);
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = r.ok;
        task.message = r.message;
        task.items = std::move(r.items);
    });
}

void onPrevClicked(App* a) {
    if (a->busy || a->modeSearch || a->page <= 1) return;
    --a->page;
    refreshListing(a);
}

void onNextClicked(App* a) {
    if (a->busy || a->modeSearch) return;
    ++a->page;
    refreshListing(a);
}

void onSearchClicked(App* a) {
    if (a->busy) return;
    std::string query = gtk_entry_get_text(GTK_ENTRY(a->searchEntry));
    if (trim(query).empty()) {
        setLabelText(a->statusLabel, "Digite algo para pesquisar.");
        setStatusIcon(a, "!", true);
        return;
    }
    a->modeSearch = true;
    a->lastQuery = query;
    a->inSeriesPage = false;
    showMainPage(a, "home");
    setLabelText(a->pageLabel, "Pesquisa");
    startTask(a, TaskKind::List, "", [query](Task& task) {
        ListResult r = searchTitles(query, task);
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = r.ok;
        task.message = r.message;
        task.items = std::move(r.items);
    });
}

void rerunCurrentCatalog(App* a) {
    if (a->modeSearch && !a->lastQuery.empty()) {
        std::string query = a->lastQuery;
        a->inSeriesPage = false;
        showMainPage(a, "home");
        startTask(a, TaskKind::List, "", [query](Task& task) {
            ListResult r = searchTitles(query, task);
            std::lock_guard<std::mutex> lock(task.m);
            task.ok = r.ok;
            task.message = r.message;
            task.items = std::move(r.items);
        });
    } else {
        a->page = 1;
        refreshListing(a);
    }
}

void onTabClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    int tab = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "tab-index"));
    if (tab == 3) {
        onLibraryNavClicked(a);
        updateTabButtons(a);
        return;
    }
    if (a->busy) return;
    a->tab = tab;
    updateTabButtons(a);
    a->inSeriesPage = false;
    showMainPage(a, "home");
    if (a->modeSearch) {
        rerunCurrentCatalog(a);
    } else {
        a->page = 1;
        refreshListing(a);
    }
}

void onDownloadSeasonClicked(App* a) {
    if (a->busy || !a->inSeriesPage) return;
    int seasonIndex = gtk_combo_box_get_active(GTK_COMBO_BOX(a->seasonCombo));
    if (seasonIndex < 0 || seasonIndex >= static_cast<int>(a->seasons.size())) return;
    int season = a->seasons[static_cast<size_t>(seasonIndex)];
    std::vector<Episode> seasonEpisodes;
    for (const Episode& ep : a->seriesEpisodes)
        if (ep.season == season) seasonEpisodes.push_back(ep);
    std::sort(seasonEpisodes.begin(), seasonEpisodes.end(),
              [](const Episode& lhs, const Episode& rhs) { return lhs.number < rhs.number; });
    if (seasonEpisodes.empty()) {
        setLabelText(a->statusLabel, "Nenhum episódio nesta temporada.");
        return;
    }
    std::string seriesTitle = a->seriesTitle;
    std::string seriesUrl = a->currentSeries.url;
    std::string posterHint = a->seriesPosterUrl;
    DetailMetadata metadata = a->seriesMetadata;
    std::vector<Episode> allEpisodes = a->seriesEpisodes;
    std::string folder = a->settings.downloadFolder;
    bool subfolders = a->settings.createSubfolders;
    makeDirs(folder);
    startTask(a, TaskKind::Download, seasonEpisodes[0].url,
              [seriesTitle, seriesUrl, seasonEpisodes, folder, subfolders, metadata, allEpisodes,
               posterHint](Task& task) {
                  runSeasonDownload(task, seriesTitle, seriesUrl, seasonEpisodes, folder, subfolders,
                                    metadata, allEpisodes, posterHint);
              });
}

void onBackClicked(App* a) {
    a->inSeriesPage = false;
    showMainPage(a, "home");
    setLabelText(a->statusLabel, "Pronto");
    setStatusIcon(a, "✓", false);
}

void onEpisodeDownloadClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "ep-index"));
    startEpisodeDownload(a, idx);
}

void onEpisodeWatchClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->busy) return;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "ep-index"));
    if (idx < 0 || idx >= static_cast<int>(a->seriesEpisodes.size())) return;
    const Episode& ep = a->seriesEpisodes[static_cast<size_t>(idx)];
    watchDetailUrl(a, ep.url, a->seriesTitle + " " + ep.label, "Série", a->seriesPosterUrl);
}

void onDetailDownloadClicked(App* a) {
    if (a->busy || !a->inSeriesPage) return;
    if (a->currentSeries.type == "Série") {
        onDownloadSeasonClicked(a);
    } else {
        startFilmDownload(a, a->currentSeries);
    }
}

void onDetailWatchClicked(App* a) {
    if (a->busy || !a->inSeriesPage) return;
    if (a->currentSeries.type == "Série") {
        int seasonIndex = gtk_combo_box_get_active(GTK_COMBO_BOX(a->seasonCombo));
        if (seasonIndex < 0 || seasonIndex >= static_cast<int>(a->seasons.size())) {
            setLabelText(a->statusLabel, "Nenhuma temporada carregada para assistir.");
            setStatusIcon(a, "!", true);
            return;
        }
        int season = a->seasons[static_cast<size_t>(seasonIndex)];
        const Episode* first = nullptr;
        for (const Episode& ep : a->seriesEpisodes) {
            if (ep.season == season && (!first || ep.number < first->number)) first = &ep;
        }
        if (!first) {
            setLabelText(a->statusLabel, "Nenhum episódio nesta temporada.");
            setStatusIcon(a, "!", true);
            return;
        }
        watchDetailUrl(a, first->url, a->seriesTitle + " " + first->label, "Série",
                       a->seriesPosterUrl);
        return;
    }
    watchDetailUrl(a, a->currentSeries.url, a->currentSeries.title, "Filme",
                   a->seriesPosterUrl);
}

WatchEntry detailWatchTemplate(App* a) {
    WatchEntry entry;
    entry.key = a->currentSeries.url;
    entry.pageUrl = a->currentSeries.url;
    entry.type = a->currentSeries.type;
    entry.title = a->seriesTitle;
    entry.posterUrl = a->seriesPosterUrl;
    return entry;
}

void onDetailFavClicked(App* a) {
    if (!a->inSeriesPage) return;
    WatchEntry existing;
    bool isFavorite = findWatchEntry(a->currentSeries.url, existing) && existing.favorite;
    setWatchFlag(a->currentSeries.url, true, !isFavorite, detailWatchTemplate(a));
    updateDetailListButtons(a);
    populateWatchSections(a);
    setLabelText(a->statusLabel, isFavorite ? "Removido dos favoritos." : "Adicionado aos favoritos.");
    setStatusIcon(a, "✓", false);
}

void onDetailLaterClicked(App* a) {
    if (!a->inSeriesPage) return;
    WatchEntry existing;
    bool isLater = findWatchEntry(a->currentSeries.url, existing) && existing.watchLater;
    setWatchFlag(a->currentSeries.url, false, !isLater, detailWatchTemplate(a));
    updateDetailListButtons(a);
    populateWatchSections(a);
    setLabelText(a->statusLabel,
                 isLater ? "Removido de Assistir mais tarde." : "Adicionado em Assistir mais tarde.");
    setStatusIcon(a, "✓", false);
}

void onSeasonChanged(GtkComboBox* combo, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->updatingSeasons) return;
    int idx = gtk_combo_box_get_active(combo);
    if (idx < 0 || idx >= static_cast<int>(a->seasons.size())) return;
    populateEpisodesForSeason(a, a->seasons[static_cast<size_t>(idx)]);
}

void onCardDownloadClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->busy) return;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "item-index"));
    if (idx < 0 || idx >= static_cast<int>(a->items.size())) return;
    const Item& it = a->items[static_cast<size_t>(idx)];
    updateSelectedFromItem(a, it);
    updateHero(a);
    if (it.type == "Série") openSeries(a, it);
    else startFilmDownload(a, it);
}

void onCardWatchLocalClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    const gchar* path = static_cast<const gchar*>(g_object_get_data(G_OBJECT(btn), "local-path"));
    if (!path || !*path) return;
    playLocalPath(a, path);
}

void onHeroDownloadClicked(App* a) {
    if (a->busy || a->selectedUrl.empty()) return;
    if (a->selectedType == "Série") {
        for (const auto& it : a->items) {
            if (it.url == a->selectedUrl) {
                openSeries(a, it);
                return;
            }
        }
        Item item;
        item.title = a->selectedTitle;
        item.meta = a->selectedMeta;
        item.type = a->selectedType;
        item.url = a->selectedUrl;
        item.poster = a->selectedPoster;
        openSeries(a, item);
        return;
    }
    Item item;
    item.title = a->selectedTitle;
    item.meta = a->selectedMeta;
    item.type = a->selectedType;
    item.url = a->selectedUrl;
    item.poster = a->selectedPoster;
    startFilmDownload(a, item);
}

void onHeroWatchClicked(App* a) {
    if (a->busy || a->selectedUrl.empty()) return;
    if (a->selectedType == "Série") {
        onHeroDownloadClicked(a);
        return;
    }
    watchDetailUrl(a, a->selectedUrl, a->selectedTitle, "Filme", a->selectedPoster);
}

void onHeroPosterClicked(App* a) {
    if (a->selectedPoster.empty()) {
        setLabelText(a->statusLabel, "Este título não tem pôster disponível.");
        setStatusIcon(a, "!", true);
        return;
    }
    GtkWidget* dialogWindow = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(dialogWindow), a->selectedTitle.c_str());
    gtk_window_set_transient_for(GTK_WINDOW(dialogWindow), GTK_WINDOW(a->window));
    gtk_window_set_default_size(GTK_WINDOW(dialogWindow), 360, 560);
    gtk_window_set_position(GTK_WINDOW(dialogWindow), GTK_WIN_POS_CENTER_ON_PARENT);
    GtkWidget* scrolled = gtk_scrolled_window_new(nullptr, nullptr);
    GtkWidget* image = gtk_image_new();
    setImagePlaceholder(image);
    gtk_container_add(GTK_CONTAINER(scrolled), image);
    gtk_container_add(GTK_CONTAINER(dialogWindow), scrolled);
    gtk_widget_show_all(dialogWindow);
    requestImageMode(image, a->selectedPoster, kImagePosterLarge);
}

void onListSelectionChanged(GtkTreeSelection* sel, gpointer data) {
    App* a = static_cast<App*>(data);
    GtkTreeModel* model = nullptr;
    GtkTreeIter iter;
    if (!gtk_tree_selection_get_selected(sel, &model, &iter)) return;
    gchar* title = nullptr;
    gchar* type = nullptr;
    gchar* url = nullptr;
    gtk_tree_model_get(model, &iter, 0, &title, 2, &type, 3, &url, -1);
    a->selectedTitle = title ? title : "";
    a->selectedType = type ? type : "";
    a->selectedUrl = url ? url : "";
    a->selectedPoster.clear();
    a->selectedMeta.clear();
    g_free(title);
    g_free(type);
    g_free(url);
    for (const auto& it : a->items) {
        if (it.url == a->selectedUrl) {
            a->selectedPoster = it.poster;
            a->selectedMeta = it.meta;
            break;
        }
    }
    updateHero(a);
}

void onListRowActivated(GtkTreeView*, GtkTreePath*, GtkTreeViewColumn*, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->busy) return;
    if (a->selectedType == "Série") {
        for (const auto& it : a->items) {
            if (it.url == a->selectedUrl) {
                openSeries(a, it);
                return;
            }
        }
    } else {
        for (const auto& it : a->items) {
            if (it.url == a->selectedUrl) {
                openSeries(a, it);
                return;
            }
        }
        Item item;
        item.title = a->selectedTitle;
        item.meta = a->selectedMeta;
        item.type = a->selectedType;
        item.url = a->selectedUrl;
        item.poster = a->selectedPoster;
        openSeries(a, item);
    }
}

void onFlowSelectionChanged(GtkFlowBox* box, gpointer data) {
    App* a = static_cast<App*>(data);
    GList* sel = gtk_flow_box_get_selected_children(box);
    if (sel) {
        GtkFlowBoxChild* child = GTK_FLOW_BOX_CHILD(sel->data);
        int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(child), "item-index"));
        if (idx >= 0 && idx < static_cast<int>(a->items.size())) {
            updateSelectedFromItem(a, a->items[static_cast<size_t>(idx)]);
            updateHero(a);
        }
        g_list_free(sel);
    }
}

void onFlowChildActivated(GtkFlowBox*, GtkFlowBoxChild* child, gpointer data) {
    App* a = static_cast<App*>(data);
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(child), "item-index"));
    if (idx < 0 || idx >= static_cast<int>(a->items.size())) return;
    const Item& it = a->items[static_cast<size_t>(idx)];
    updateSelectedFromItem(a, it);
    updateHero(a);
    openSeries(a, it);
}

void onViewToggle(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    a->listViewMode = !a->listViewMode;
    if (a->listViewMode) {
        gtk_stack_set_visible_child_name(GTK_STACK(a->viewStack), "list");
        gtk_button_set_label(btn, "Ver: Grade");
    } else {
        gtk_stack_set_visible_child_name(GTK_STACK(a->viewStack), "posters");
        gtk_button_set_label(btn, "Ver: Lista");
    }
}

// ---------- filters ----------

std::string activeGenreSlugFromCombo(App* a) {
    const gchar* id = gtk_combo_box_get_active_id(GTK_COMBO_BOX(a->filterGenreCombo));
    std::string slug = id ? id : "";
    return slug;
}

void populateGenreCombo(App* a) {
    std::string previousSlug = activeGenreSlugFromCombo(a);
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(a->filterGenreCombo));
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(a->filterGenreCombo), "", "Todos os gêneros");
    for (const GenreOption& option : a->genreOptions)
        gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(a->filterGenreCombo), option.slug.c_str(),
                                  option.label.c_str());
    int activeIndex = 0;
    for (int i = 0; i < static_cast<int>(a->genreOptions.size()); ++i) {
        if (a->genreOptions[static_cast<size_t>(i)].slug == previousSlug) activeIndex = i + 1;
    }
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->filterGenreCombo), activeIndex);
}

void startGenreFetch(App* a) {
    if (a->genresRequested) return;
    a->genresRequested = true;
    // Busca gêneros em segundo plano usando a mesma Task (quando a UI estiver livre
    // o timer encadeia esta chamada após a listagem inicial).
    startTask(a, TaskKind::Genres, "", [](Task& task) {
        std::vector<GenreOption> options = fetchGenreOptions();
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = true;
        task.genreOptions = std::move(options);
    });
}

void onFilterToggleClicked(App* a) {
    if (a->filterPopover) gtk_popover_popup(GTK_POPOVER(a->filterPopover));
}

void onFilterApplyClicked(App* a) {
    if (a->busy) return;
    if (a->filterPopover) gtk_popover_popdown(GTK_POPOVER(a->filterPopover));
    std::string yearFilter = gtk_entry_get_text(GTK_ENTRY(a->filterYearEntry));
    std::string genreSlug = activeGenreSlugFromCombo(a);
    std::string actorFilter = gtk_entry_get_text(GTK_ENTRY(a->filterActorEntry));
    std::string subgenreFilter = gtk_entry_get_text(GTK_ENTRY(a->filterSubgenreEntry));
    std::string directorFilter = gtk_entry_get_text(GTK_ENTRY(a->filterDirectorEntry));
    if (trim(yearFilter).empty() && genreSlug.empty() && trim(actorFilter).empty() &&
        trim(subgenreFilter).empty() && trim(directorFilter).empty()) {
        setLabelText(a->statusLabel, "Nenhum filtro preenchido. Use Limpar filtros para recarregar.");
        return;
    }
    a->inSeriesPage = false;
    showMainPage(a, "home");
    std::vector<Item> baseItems = a->items;
    int tabKind = a->modeSearch ? 0 : a->tab;
    std::string query = a->modeSearch ? a->lastQuery : "";
    startTask(a, TaskKind::List, "", [baseItems, tabKind, query, yearFilter, genreSlug,
                                      actorFilter, subgenreFilter, directorFilter](Task& task) {
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.status = "Aplicando filtros...";
        }
        ListResult r = applyFilters(task, baseItems, tabKind, query, yearFilter, genreSlug,
                                    actorFilter, subgenreFilter, directorFilter);
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = r.ok;
        task.message = r.message;
        task.items = std::move(r.items);
    });
}

void onFilterClearClicked(App* a) {
    if (a->busy) return;
    gtk_entry_set_text(GTK_ENTRY(a->filterYearEntry), "");
    gtk_entry_set_text(GTK_ENTRY(a->filterActorEntry), "");
    gtk_entry_set_text(GTK_ENTRY(a->filterSubgenreEntry), "");
    gtk_entry_set_text(GTK_ENTRY(a->filterDirectorEntry), "");
    gtk_combo_box_set_active(GTK_COMBO_BOX(a->filterGenreCombo), 0);
    if (a->filterPopover) gtk_popover_popdown(GTK_POPOVER(a->filterPopover));
    setLabelText(a->statusLabel, "Filtros limpos.");
    rerunCurrentCatalog(a);
}

void onLibraryRefreshClicked(App* a) { refreshLibrary(a); }

// ---------- timer ----------

gboolean onTimer(gpointer data) {
    App* a = static_cast<App*>(data);
    bool active = false, done = false, ok = false;
    TaskKind kind = TaskKind::None;
    double progress = -1.0;
    std::string status, info, message, poster, detailTitle, detailMeta, speedText, downloadingUrl;
    DetailMetadata metadata;
    std::vector<Item> items;
    std::vector<Episode> episodes;
    std::vector<GenreOption> genreOptions;
    std::vector<std::pair<std::string, std::string>> castPhotos;
    {
        std::lock_guard<std::mutex> lock(a->task.m);
        active = a->task.active;
        done = a->task.done;
        ok = a->task.ok;
        kind = a->task.kind;
        progress = a->task.progress;
        status = a->task.status;
        info = a->task.info;
        message = a->task.message;
        speedText = a->task.speedText;
        downloadingUrl = a->task.downloadingUrl;
        if (done) {
            items = a->task.items;
            episodes = a->task.episodes;
            poster = a->task.poster;
            detailTitle = a->task.detailTitle;
            detailMeta = a->task.detailMeta;
            metadata = a->task.metadata;
            genreOptions = a->task.genreOptions;
            castPhotos = a->task.castPhotos;
        }
    }
    if (!active) return G_SOURCE_CONTINUE;
    if (!status.empty()) {
        setLabelText(a->statusLabel, status);
        if (kind == TaskKind::Download) setLabelText(a->downloadsStatusLabel, status);
    }
    if (!info.empty()) {
        setLabelText(a->infoLabel, info);
        gtk_widget_set_visible(a->infoLabel, TRUE);
        if (kind == TaskKind::Download) setLabelText(a->downloadsInfoLabel, info);
    }
    if (progress >= 0.0) {
        gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->progress), progress);
        if (a->downloadsProgress)
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->downloadsProgress), progress);
    } else if (done) {
        gtk_progress_bar_pulse(GTK_PROGRESS_BAR(a->progress));
    }
    if (!speedText.empty() && kind == TaskKind::Download) {
        setLabelText(a->speedLabel, "↓ " + speedText + " · 1 download ativo");
    }
    for (const auto& entry : a->cardProgressByUrl) {
        bool isActiveCard = kind == TaskKind::Download && !downloadingUrl.empty() &&
                            entry.first == downloadingUrl;
        gtk_widget_set_visible(entry.second, isActiveCard);
        if (isActiveCard && progress >= 0.0)
            gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(entry.second), progress);
    }
    if (!done) return G_SOURCE_CONTINUE;

    {
        std::lock_guard<std::mutex> lock(a->task.m);
        a->task.active = false;
        a->task.done = false;
    }
    setBusy(a, false);
    setLabelText(a->speedLabel, "");

    if (kind == TaskKind::List) {
        if (ok) {
            std::vector<Item> displayItems = items;
            if (a->modeSearch && a->tab != 0) {
                std::string wantedType = a->tab == 1 ? "Filme" : "Série";
                std::vector<Item> filtered;
                for (const Item& it : displayItems)
                    if (it.type == wantedType) filtered.push_back(it);
                displayItems = filtered;
            }
            fillListStore(a, displayItems);
        }
        if (!a->genresLoaded && !a->genresRequested) startGenreFetch(a);
    } else if (kind == TaskKind::Genres) {
        a->genreOptions = genreOptions;
        a->genresLoaded = true;
        populateGenreCombo(a);
    } else if (kind == TaskKind::Series) {
        if (ok) {
            a->seriesMetadata = metadata;
            if (!detailTitle.empty()) a->seriesTitle = detailTitle;
            if (!detailMeta.empty()) a->seriesMeta = detailMeta;
            if (!poster.empty()) {
                a->seriesPosterUrl = poster;
                if (a->inSeriesPage) {
                    setImagePlaceholder(a->seriesPoster);
                    requestImageMode(a->seriesPoster, poster, kImagePortraitBig);
                }
            }
            if (a->inSeriesPage) {
                gtk_label_set_markup(
                    GTK_LABEL(a->seriesTitleLabel),
                    ("<span size='x-large' weight='bold' color='#FFFFFF'>" + escapeMarkup(a->seriesTitle) + "</span>").c_str());
                setLabelText(a->seriesMetaLabel, a->seriesMeta);
                setLabelText(a->seriesSynopsisLabel, metadata.synopsis);
                gtk_widget_set_visible(a->seriesSynopsisLabel, !metadata.synopsis.empty());
            }
            a->seriesEpisodes = episodes;
            a->seasons.clear();
            for (const auto& ep : episodes) {
                if (std::find(a->seasons.begin(), a->seasons.end(), ep.season) == a->seasons.end())
                    a->seasons.push_back(ep.season);
            }
            std::sort(a->seasons.begin(), a->seasons.end());
            if (a->inSeriesPage) {
                setLabelText(a->seriesMetaLabel,
                             buildDetailMetaLine(metadata, static_cast<int>(a->seasons.size()),
                                                 static_cast<int>(episodes.size())));
                std::string ficha;
                auto addFichaRow = [&](const char* label, const std::string& value) {
                    if (value.empty()) return;
                    if (!ficha.empty()) ficha += "\n";
                    ficha += label;
                    ficha += value;
                };
                addFichaRow("Direção:  ", metadata.directorText);
                addFichaRow("Elenco principal:  ", metadata.castText);
                if (!metadata.genres.empty()) {
                    std::string genres;
                    for (size_t gi = 0; gi < metadata.genres.size(); ++gi) {
                        if (gi) genres += ", ";
                        genres += metadata.genres[gi];
                    }
                    addFichaRow("Gêneros:  ", genres);
                }
                addFichaRow("Ano:  ", metadata.year);
                if (a->fichaLabel) {
                    setLabelText(a->fichaLabel, ficha);
                    gtk_widget_set_visible(a->fichaLabel, !ficha.empty());
                }
                if (a->seriesCastBox) {
                    clearContainer(a->seriesCastBox);
                    for (const auto& photo : castPhotos) {
                        GtkWidget* column = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
                        GtkWidget* photoImage = gtk_image_new();
                        addClass(photoImage, "card-image");
                        gtk_widget_set_size_request(photoImage, 56, 56);
                        setImagePlaceholder(photoImage);
                        gtk_box_pack_start(GTK_BOX(column), photoImage, FALSE, FALSE, 0);
                        requestImageMode(photoImage, photo.second, kImageSquareThumb);
                        GtkWidget* photoName = gtk_label_new(photo.first.c_str());
                        addClass(photoName, "card-subtitle");
                        gtk_label_set_max_width_chars(GTK_LABEL(photoName), 10);
                        gtk_label_set_ellipsize(GTK_LABEL(photoName), PANGO_ELLIPSIZE_END);
                        gtk_label_set_xalign(GTK_LABEL(photoName), 0.5f);
                        gtk_box_pack_start(GTK_BOX(column), photoName, FALSE, FALSE, 0);
                        gtk_box_pack_start(GTK_BOX(a->seriesCastBox), column, FALSE, FALSE, 0);
                    }
                    gtk_widget_show_all(a->seriesCastBox);
                    gtk_widget_set_visible(a->seriesCastBox, !castPhotos.empty());
                }
                if (a->trailerImage && !a->seriesPosterUrl.empty()) {
                    requestImageMode(a->trailerImage, a->seriesPosterUrl, kImageCardLandscape);
                }
                bool isSeriesDetail = a->currentSeries.type == "Série";
                if (a->detailSeasonRow)
                    gtk_widget_set_visible(a->detailSeasonRow, isSeriesDetail);
                if (a->episodesTitleLabel)
                    gtk_widget_set_visible(a->episodesTitleLabel, isSeriesDetail);
                if (a->episodesScroll)
                    gtk_widget_set_visible(a->episodesScroll, isSeriesDetail);
                if (a->detailDownloadBtn) {
                    gtk_button_set_label(GTK_BUTTON(a->detailDownloadBtn),
                                         isSeriesDetail ? "⬇ Baixar temporada" : "⬇ Baixar");
                }
                updateDetailListButtons(a);
            }
            a->updatingSeasons = true;
            gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(a->seasonCombo));
            for (int season : a->seasons) {
                std::string label = "Temporada " + std::to_string(season);
                gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(a->seasonCombo),
                                          std::to_string(season).c_str(), label.c_str());
            }
            if (!a->seasons.empty()) gtk_combo_box_set_active(GTK_COMBO_BOX(a->seasonCombo), 0);
            a->updatingSeasons = false;
            clearContainer(a->episodesList);
            if (a->seasons.empty()) {
                GtkWidget* row = gtk_list_box_row_new();
                GtkWidget* label = gtk_label_new("Nenhum episódio encontrado.");
                gtk_widget_set_sensitive(row, FALSE);
                gtk_container_add(GTK_CONTAINER(row), label);
                gtk_container_add(GTK_CONTAINER(a->episodesList), row);
                gtk_widget_show_all(a->episodesList);
            } else {
                populateEpisodesForSeason(a, a->seasons[0]);
            }
        }
    } else if (kind == TaskKind::Download) {
        std::string historyEntry = message.empty() ? info : message;
        if (!historyEntry.empty()) {
            a->downloadHistory.push_back(historyEntry);
            if (a->downloadsHistory) {
                GtkWidget* row = gtk_list_box_row_new();
                GtkWidget* label = gtk_label_new(historyEntry.c_str());
                gtk_label_set_line_wrap(GTK_LABEL(label), TRUE);
                gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
                gtk_container_add(GTK_CONTAINER(row), label);
                gtk_container_add(GTK_CONTAINER(a->downloadsHistory), row);
                gtk_widget_show_all(a->downloadsHistory);
            }
        }
        populateWatchSections(a);
        refreshLibrary(a);
    }

    if (progress >= 1.0) gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->progress), 1.0);
    bool hasError = message.find("Erro") != std::string::npos || message.find("Falha") != std::string::npos ||
                    message.find("Nenhum") != std::string::npos;
    if (!message.empty()) {
        setLabelText(a->statusLabel, message);
        setStatusIcon(a, hasError ? "!" : "✓", hasError);
    } else if (kind == TaskKind::Series && ok) {
        setLabelText(a->statusLabel, "Detalhes carregados. Escolha uma opção para baixar ou assistir.");
        setStatusIcon(a, "✓", false);
    } else if (ok) {
        setLabelText(a->statusLabel, "Pronto");
        setStatusIcon(a, "✓", false);
    }
    return G_SOURCE_CONTINUE;
}

bool parseHexColor(const std::string& hex, int& red, int& green, int& blue) {
    if (hex.size() != 7 || hex[0] != '#') return false;
    unsigned int value = 0;
    for (size_t i = 1; i < hex.size(); ++i) {
        char c = hex[i];
        value <<= 4;
        if (c >= '0' && c <= '9') value += static_cast<unsigned int>(c - '0');
        else if (c >= 'a' && c <= 'f') value += static_cast<unsigned int>(c - 'a' + 10);
        else if (c >= 'A' && c <= 'F') value += static_cast<unsigned int>(c - 'A' + 10);
        else return false;
    }
    red = static_cast<int>((value >> 16) & 0xFF);
    green = static_cast<int>((value >> 8) & 0xFF);
    blue = static_cast<int>(value & 0xFF);
    return true;
}

std::string formatHexColor(int red, int green, int blue) {
    char buffer[8];
    std::snprintf(buffer, sizeof(buffer), "#%02X%02X%02X", red, green, blue);
    return buffer;
}

std::string lightenHexColor(const std::string& hex) {
    int red = 0, green = 0, blue = 0;
    if (!parseHexColor(hex, red, green, blue)) return "#F6121D";
    auto lighten = [](int channel) { return channel + (255 - channel) * 12 / 100; };
    return formatHexColor(lighten(red), lighten(green), lighten(blue));
}

void replaceAllText(std::string& text, const std::string& from, const std::string& to) {
    size_t pos = 0;
    while ((pos = text.find(from, pos)) != std::string::npos) {
        text.replace(pos, from.size(), to);
        pos += to.size();
    }
}

const char* kAppCss = R"CSS(
window { background-color: #0B0B0B; color: #FFFFFF; font-family: "Segoe UI", "DejaVu Sans", "Liberation Sans", sans-serif; }
.sidebar { background-color: #141414; border-right: 1px solid #262626; }
.app-title { color: #FFFFFF; font-size: 15px; font-weight: bold; text-shadow: none; }
.sidebar-item {
  background: transparent; border: none; box-shadow: none;
  border-radius: 0 8px 8px 0; padding: 9px 6px; color: #CCCCCC;
  border-left: 3px solid transparent;
}
.sidebar-item button, .sidebar-item label { color: #CCCCCC; }
.sidebar-item:hover { background-color: #1A1A1A; }
.sidebar-active { background-color: #262626; border-left: 3px solid #E50914; }
.sidebar-active label { color: #FFFFFF; font-weight: bold; text-shadow: none; }
.header-bar { background-color: #141414; border-bottom: 1px solid #262626; padding: 6px 12px; }
.search-entry {
  background-color: #1A1A1A; border: 1px solid #262626; border-radius: 8px;
  color: #FFFFFF; padding: 5px 10px;
}
.search-entry entry, entry.search-entry { background-color: #1A1A1A; color: #FFFFFF; }
entry { background-color: #1A1A1A; border: 1px solid #262626; border-radius: 8px; color: #FFFFFF; padding: 5px 8px; }
entry:focus { border-color: #E50914; }
.btn-primary {
  background-color: #E50914; background-image: none; border: 1px solid #E50914;
  border-radius: 8px; color: #FFFFFF; padding: 5px 11px; font-weight: bold;
  box-shadow: none;
}
.btn-primary label { color: #FFFFFF; font-weight: bold; text-shadow: none; }
.btn-primary:hover { background-color: #F6121D; }
.btn-primary:disabled { background-color: #3A3A3A; border-color: #3A3A3A; }
.btn-dark {
  background-color: #262626; background-image: none; border: 1px solid #333333;
  border-radius: 8px; color: #FFFFFF; padding: 5px 11px; box-shadow: none;
}
.btn-dark label { color: #FFFFFF; }
.btn-card { padding: 3px 8px; font-size: 11px; border-radius: 6px; }
.ficha-box {
  background-color: #141414; border: 1px solid #262626; border-radius: 10px; padding: 12px;
}
.trailer-play {
  background-color: rgba(20,20,20,0.85); color: #FFFFFF; border: 1px solid #333333;
  border-radius: 999px; padding: 10px 16px; font-size: 20px; box-shadow: none; text-shadow: none;
}
.hero-frame { background-color: #141414; border: 1px solid #262626; border-radius: 12px; }
.hero-text-bg { background-color: rgba(0,0,0,0.62); border-radius: 10px; padding: 16px 20px; }
.card-image { background-color: #1A1A1A; }
.hero-meta { color: #F5C518; font-size: 13px; }
.hero-sub { color: #CCCCCC; font-size: 13px; }
.pill-container {
  background-color: #141414; border: 1px solid #262626; border-radius: 999px; padding: 3px;
}
.pill-tab {
  background: transparent; background-image: none; border: none; box-shadow: none;
  border-radius: 999px; padding: 6px 16px; color: #AAAAAA;
}
.pill-tab label { color: #AAAAAA; }
.pill-active { background-color: #333333; }
.pill-active label { color: #FFFFFF; font-weight: bold; }
.section-title { color: #FFFFFF; font-size: 17px; font-weight: bold; }
.card-title { color: #FFFFFF; font-weight: bold; font-size: 13px; }
.card-subtitle { color: #999999; font-size: 12px; }
.dim-label { color: #999999; font-size: 12px; }
.type-badge {
  background-color: #E50914; color: #FFFFFF; border-radius: 6px;
  padding: 3px 8px; font-size: 11px; font-weight: bold;
}
.state-download, .state-done {
  border-radius: 999px; padding: 2px 0; font-weight: bold; font-size: 11px;
}
.state-download { background-color: rgba(20,20,20,0.85); color: #FFFFFF; }
.state-done { background-color: #1DB954; color: #FFFFFF; }
.card-progress trough { background-color: rgba(38,38,38,0.85); border: none; }
.card-progress progress { background-color: #E50914; border: none; }
progressbar trough { background-color: #262626; border: none; border-radius: 4px; }
progressbar progress { background-color: #E50914; border: none; border-radius: 4px; }
.status-bar { background-color: #141414; border-top: 1px solid #262626; padding: 8px 14px; }
.status-ok { color: #1DB954; font-weight: bold; }
.status-error { color: #D13438; font-weight: bold; }
.status-text { color: #CCCCCC; font-size: 13px; }
.speed-text { color: #999999; font-size: 12px; }
.info-text { color: #999999; font-size: 12px; }
.episode-row { background-color: #141414; border-bottom: 1px solid #262626; }
.episode-row:hover { background-color: #1A1A1A; }
listbox, list { background-color: #0B0B0B; }
list row { background-color: #141414; }
flowboxchild { background-color: transparent; border-radius: 10px; padding: 4px; }
flowboxchild:selected { background-color: #1A1A1A; box-shadow: inset 0 0 0 2px #E50914; color: #FFFFFF; }
flowboxchild:selected label { color: #FFFFFF; }
treeview { background-color: #141414; color: #FFFFFF; }
treeview:selected { background-color: #262626; color: #FFFFFF; }
treeview header button { background-color: #1A1A1A; background-image: none; color: #CCCCCC; border-bottom: 1px solid #262626; }
treeview header button label { color: #CCCCCC; }
popover { background-color: #141414; border: 1px solid #262626; border-radius: 10px; }
popover label { color: #FFFFFF; }
combobox button, combobox > button { background-color: #1A1A1A; background-image: none; border: 1px solid #262626; border-radius: 8px; color: #FFFFFF; box-shadow: none; }
combobox button label, combobox > button label { color: #FFFFFF; }
combobox arrow { color: #FFFFFF; }
scrolledwindow { background-color: #0B0B0B; }
scrolledwindow viewport { background-color: #0B0B0B; }
viewport { background-color: #0B0B0B; }
checkbutton label { color: #CCCCCC; }
scrollbar { background-color: #141414; }
scrollbar slider { background-color: #333333; border-radius: 6px; }
)CSS";

std::string buildAppCss(const std::string& accentColor) {
    std::string css = kAppCss;
    replaceAllText(css, "#F6121D", lightenHexColor(accentColor));
    replaceAllText(css, "#E50914", accentColor);
    return css;
}

void applyAppCss(App* a) {
    if (!a->cssProvider) {
        a->cssProvider = gtk_css_provider_new();
        gtk_style_context_add_provider_for_screen(gdk_screen_get_default(),
                                                  GTK_STYLE_PROVIDER(a->cssProvider),
                                                  GTK_STYLE_PROVIDER_PRIORITY_APPLICATION);
    }
    GError* cssError = nullptr;
    std::string css = buildAppCss(a->settings.accentColor);
    gtk_css_provider_load_from_data(a->cssProvider, css.c_str(), -1, &cssError);
    if (cssError) g_error_free(cssError);
}

void onSettingsAccentColorSet(GtkColorButton* button, App* a) {
    GdkRGBA color;
    gtk_color_chooser_get_rgba(GTK_COLOR_CHOOSER(button), &color);
    int red = static_cast<int>(color.red * 255.0 + 0.5);
    int green = static_cast<int>(color.green * 255.0 + 0.5);
    int blue = static_cast<int>(color.blue * 255.0 + 0.5);
    a->settings.accentColor = formatHexColor(red, green, blue);
    saveSettings(a->settings);
    applyAppCss(a);
    setLabelText(a->settingsStatusLabel, "Cor de destaque atualizada.");
}

}  // namespace

int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    gtk_init(&argc, &argv);

    App app;
    app.settings = loadSettings();
    makeDirs(app.settings.downloadFolder);

    applyAppCss(&app);

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "Saimo TV Downloader");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 1280, 820);
    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);

    GtkWidget* rootBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 0);
    gtk_container_add(GTK_CONTAINER(app.window), rootBox);

    // Header: nome do app à esquerda, busca à direita.
    GtkWidget* header = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    addClass(header, "header-bar");
    GtkWidget* appTitle = makeLabel("Saimo TV Downloader", "app-title");
    gtk_box_pack_start(GTK_BOX(header), appTitle, FALSE, FALSE, 0);
    GtkWidget* headerSpacer = gtk_label_new("");
    gtk_widget_set_hexpand(headerSpacer, TRUE);
    gtk_box_pack_start(GTK_BOX(header), headerSpacer, TRUE, TRUE, 0);
    app.searchEntry = gtk_search_entry_new();
    addClass(app.searchEntry, "search-entry");
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.searchEntry), "Pesquisar filme ou séries...");
    gtk_widget_set_size_request(app.searchEntry, 340, -1);
    g_signal_connect_swapped(app.searchEntry, "activate", G_CALLBACK(onSearchClicked), &app);
    gtk_box_pack_start(GTK_BOX(header), app.searchEntry, FALSE, FALSE, 0);
    app.filterBtn = gtk_button_new_with_label("Filtros");
    addClass(app.filterBtn, "btn-dark");
    g_signal_connect_swapped(app.filterBtn, "clicked", G_CALLBACK(onFilterToggleClicked), &app);
    gtk_box_pack_start(GTK_BOX(header), app.filterBtn, FALSE, FALSE, 0);
    app.searchBtn = gtk_button_new_with_label("Pesquisar");
    addClass(app.searchBtn, "btn-primary");
    g_signal_connect_swapped(app.searchBtn, "clicked", G_CALLBACK(onSearchClicked), &app);
    gtk_box_pack_start(GTK_BOX(header), app.searchBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(rootBox), header, FALSE, FALSE, 0);

    GtkWidget* bodyBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 0);
    gtk_box_pack_start(GTK_BOX(rootBox), bodyBox, TRUE, TRUE, 0);

    // Sidebar
    GtkWidget* sidebar = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    addClass(sidebar, "sidebar");
    gtk_widget_set_size_request(sidebar, 212, -1);
    gtk_widget_set_margin_top(sidebar, 14);

    app.navHomeBtn = makeNavButton(&app, "user-home", "Home");
    g_signal_connect_swapped(app.navHomeBtn, "clicked", G_CALLBACK(onHomeNavClicked), &app);
    gtk_box_pack_start(GTK_BOX(sidebar), app.navHomeBtn, FALSE, FALSE, 0);
    app.navDownloadsBtn = makeNavButton(&app, "document-save", "Downloads");
    g_signal_connect_swapped(app.navDownloadsBtn, "clicked", G_CALLBACK(onDownloadsNavClicked), &app);
    gtk_box_pack_start(GTK_BOX(sidebar), app.navDownloadsBtn, FALSE, FALSE, 0);
    app.navLibraryBtn = makeNavButton(&app, "folder", "Library");
    g_signal_connect_swapped(app.navLibraryBtn, "clicked", G_CALLBACK(onLibraryNavClicked), &app);
    gtk_box_pack_start(GTK_BOX(sidebar), app.navLibraryBtn, FALSE, FALSE, 0);
    app.navFavoritesBtn = makeNavButton(&app, "starred", "Favoritos");
    g_signal_connect_swapped(app.navFavoritesBtn, "clicked", G_CALLBACK(onFavoritesNavClicked), &app);
    gtk_box_pack_start(GTK_BOX(sidebar), app.navFavoritesBtn, FALSE, FALSE, 0);
    app.navWatchLaterBtn = makeNavButton(&app, "alarm", "Assistir mais tarde");
    g_signal_connect_swapped(app.navWatchLaterBtn, "clicked", G_CALLBACK(onWatchLaterNavClicked), &app);
    gtk_box_pack_start(GTK_BOX(sidebar), app.navWatchLaterBtn, FALSE, FALSE, 0);
    app.navSettingsBtn = makeNavButton(&app, "preferences-system", "Settings");
    g_signal_connect_swapped(app.navSettingsBtn, "clicked", G_CALLBACK(onSettingsNavClicked), &app);
    gtk_box_pack_start(GTK_BOX(sidebar), app.navSettingsBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(bodyBox), sidebar, FALSE, FALSE, 0);

    app.mainStack = gtk_stack_new();
    gtk_box_pack_start(GTK_BOX(bodyBox), app.mainStack, TRUE, TRUE, 0);

    // ---- Home page ----
    GtkWidget* homeScroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(homeScroll), GTK_POLICY_NEVER, GTK_POLICY_AUTOMATIC);
    GtkWidget* homeContent = gtk_box_new(GTK_ORIENTATION_VERTICAL, 14);
    gtk_container_set_border_width(GTK_CONTAINER(homeContent), 16);
    gtk_container_add(GTK_CONTAINER(homeScroll), homeContent);

    // Hero
    GtkWidget* heroOverlay = gtk_overlay_new();
    addClass(heroOverlay, "hero-frame");
    gtk_widget_set_size_request(heroOverlay, -1, 240);
    app.heroImage = gtk_image_new();
    addClass(app.heroImage, "card-image");
    gtk_widget_set_size_request(app.heroImage, 1000, 240);
    gtk_widget_set_hexpand(app.heroImage, TRUE);
    gtk_container_add(GTK_CONTAINER(heroOverlay), app.heroImage);
    GtkWidget* heroTextBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    addClass(heroTextBox, "hero-text-bg");
    gtk_widget_set_size_request(heroTextBox, 580, -1);
    gtk_widget_set_halign(heroTextBox, GTK_ALIGN_START);
    gtk_widget_set_valign(heroTextBox, GTK_ALIGN_CENTER);
    gtk_widget_set_margin_start(heroTextBox, 18);
    gtk_widget_set_margin_top(heroTextBox, 18);
    gtk_widget_set_margin_start(heroTextBox, 22);
    gtk_widget_set_margin_top(heroTextBox, 34);
    gtk_widget_set_margin_end(heroTextBox, 22);
    app.heroTitleLabel = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app.heroTitleLabel), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(app.heroTitleLabel), TRUE);
    gtk_box_pack_start(GTK_BOX(heroTextBox), app.heroTitleLabel, FALSE, FALSE, 0);
    app.heroMetaLabel = makeLabel("", "hero-meta");
    gtk_box_pack_start(GTK_BOX(heroTextBox), app.heroMetaLabel, FALSE, FALSE, 0);
    app.heroSubLabel = makeLabel("", "hero-sub");
    gtk_box_pack_start(GTK_BOX(heroTextBox), app.heroSubLabel, FALSE, FALSE, 0);
    GtkWidget* heroButtons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_widget_set_margin_top(heroButtons, 10);
    app.heroDownloadBtn = gtk_button_new_with_label("⬇ Baixar");
    addClass(app.heroDownloadBtn, "btn-primary");
    g_signal_connect_swapped(app.heroDownloadBtn, "clicked", G_CALLBACK(onHeroDownloadClicked), &app);
    gtk_box_pack_start(GTK_BOX(heroButtons), app.heroDownloadBtn, FALSE, FALSE, 0);
    app.heroWatchBtn = gtk_button_new_with_label("▶ Assistir");
    addClass(app.heroWatchBtn, "btn-primary");
    g_signal_connect_swapped(app.heroWatchBtn, "clicked", G_CALLBACK(onHeroWatchClicked), &app);
    gtk_box_pack_start(GTK_BOX(heroButtons), app.heroWatchBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(heroTextBox), heroButtons, FALSE, FALSE, 0);
    gtk_widget_set_valign(heroTextBox, GTK_ALIGN_CENTER);
    gtk_overlay_add_overlay(GTK_OVERLAY(heroOverlay), heroTextBox);
    app.heroPosterBtn = gtk_button_new_with_label("Ver Pôster");
    addClass(app.heroPosterBtn, "btn-dark");
    gtk_widget_set_halign(app.heroPosterBtn, GTK_ALIGN_END);
    gtk_widget_set_valign(app.heroPosterBtn, GTK_ALIGN_END);
    gtk_widget_set_margin_end(app.heroPosterBtn, 12);
    gtk_widget_set_margin_bottom(app.heroPosterBtn, 12);
    g_signal_connect_swapped(app.heroPosterBtn, "clicked", G_CALLBACK(onHeroPosterClicked), &app);
    gtk_overlay_add_overlay(GTK_OVERLAY(heroOverlay), app.heroPosterBtn);
    gtk_box_pack_start(GTK_BOX(homeContent), heroOverlay, FALSE, FALSE, 0);

    // Abas pill + alternar lista/grade
    GtkWidget* tabsRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget* pillBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 2);
    addClass(pillBox, "pill-container");
    const char* tabLabels[] = {"Todos", "Filmes", "Séries", "Baixados"};
    for (int i = 0; i < 4; ++i) {
        GtkWidget* tabBtn = gtk_button_new_with_label(tabLabels[i]);
        addClass(tabBtn, "pill-tab");
        g_object_set_data(G_OBJECT(tabBtn), "tab-index", GINT_TO_POINTER(i));
        g_signal_connect(tabBtn, "clicked", G_CALLBACK(onTabClicked), &app);
        app.tabButtons[i] = tabBtn;
        gtk_box_pack_start(GTK_BOX(pillBox), tabBtn, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(tabsRow), pillBox, FALSE, FALSE, 0);
    GtkWidget* tabsSpacer = gtk_label_new("");
    gtk_widget_set_hexpand(tabsSpacer, TRUE);
    gtk_box_pack_start(GTK_BOX(tabsRow), tabsSpacer, TRUE, TRUE, 0);
    app.viewToggleBtn = gtk_button_new_with_label("Ver: Lista");
    addClass(app.viewToggleBtn, "btn-dark");
    g_signal_connect(app.viewToggleBtn, "clicked", G_CALLBACK(onViewToggle), &app);
    gtk_box_pack_start(GTK_BOX(tabsRow), app.viewToggleBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(homeContent), tabsRow, FALSE, FALSE, 0);

    // Seções da biblioteca pessoal (cache local de progresso/favoritos)
    auto addWatchSection = [&](const char* titleText, GtkWidget** flowOut, GtkWidget** titleOut) {
        GtkWidget* title = makeLabel(titleText, "section-title");
        gtk_box_pack_start(GTK_BOX(homeContent), title, FALSE, FALSE, 0);
        GtkWidget* flow = gtk_flow_box_new();
        gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
        gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
        gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 1);
        gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 4);
        gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 10);
        gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 10);
        gtk_box_pack_start(GTK_BOX(homeContent), flow, FALSE, FALSE, 0);
        *flowOut = flow;
        *titleOut = title;
        gtk_widget_set_visible(title, FALSE);
        gtk_widget_set_visible(flow, FALSE);
    };
    addWatchSection("Continuar assistindo", &app.continueFlowBox, &app.continueSectionTitle);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(app.continueFlowBox), FALSE);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(app.continueFlowBox), 3);

    // Seção: catálogo
    GtkWidget* catalogSectionTitle = makeLabel("Mais Procurados / Tendências", "section-title");
    gtk_box_pack_start(GTK_BOX(homeContent), catalogSectionTitle, FALSE, FALSE, 0);

    app.viewStack = gtk_stack_new();
    gtk_box_pack_start(GTK_BOX(homeContent), app.viewStack, FALSE, FALSE, 0);

    app.flowBox = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(app.flowBox), GTK_SELECTION_SINGLE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(app.flowBox), FALSE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(app.flowBox), FALSE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(app.flowBox), 1);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(app.flowBox), 4);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(app.flowBox), 14);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(app.flowBox), 12);
    g_signal_connect(app.flowBox, "selected-children-changed", G_CALLBACK(onFlowSelectionChanged), &app);
    g_signal_connect(app.flowBox, "child-activated", G_CALLBACK(onFlowChildActivated), &app);
    gtk_stack_add_named(GTK_STACK(app.viewStack), app.flowBox, "posters");

    app.listStore = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    app.listView = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.listStore));
    g_object_unref(app.listStore);
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(app.listView), TRUE);
    {
        const char* titles[] = {"Título", "Info", "Tipo"};
        for (int i = 0; i < 3; ++i) {
            GtkCellRenderer* renderer = gtk_cell_renderer_text_new();
            g_object_set(renderer, "ellipsize", PANGO_ELLIPSIZE_END, nullptr);
            GtkTreeViewColumn* column =
                gtk_tree_view_column_new_with_attributes(titles[i], renderer, "text", i, nullptr);
            gtk_tree_view_column_set_resizable(column, TRUE);
            if (i == 0) {
                gtk_tree_view_column_set_expand(column, TRUE);
            } else {
                gtk_tree_view_column_set_sizing(column, GTK_TREE_VIEW_COLUMN_FIXED);
                gtk_tree_view_column_set_fixed_width(column, i == 1 ? 150 : 80);
            }
            gtk_tree_view_append_column(GTK_TREE_VIEW(app.listView), column);
        }
    }
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(app.listView)), "changed",
                     G_CALLBACK(onListSelectionChanged), &app);
    g_signal_connect(app.listView, "row-activated", G_CALLBACK(onListRowActivated), &app);
    GtkWidget* listScroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_widget_set_size_request(listScroll, -1, 360);
    gtk_container_add(GTK_CONTAINER(listScroll), app.listView);
    gtk_stack_add_named(GTK_STACK(app.viewStack), listScroll, "list");
    gtk_stack_set_visible_child_name(GTK_STACK(app.viewStack), "posters");

    // Paginação
    GtkWidget* paginationRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_widget_set_halign(paginationRow, GTK_ALIGN_CENTER);
    app.prevBtn = gtk_button_new_with_label("‹ Anterior");
    addClass(app.prevBtn, "btn-dark");
    g_signal_connect_swapped(app.prevBtn, "clicked", G_CALLBACK(onPrevClicked), &app);
    gtk_box_pack_start(GTK_BOX(paginationRow), app.prevBtn, FALSE, FALSE, 0);
    app.pageLabel = makeLabel("Filmes", "dim-label");
    gtk_box_pack_start(GTK_BOX(paginationRow), app.pageLabel, FALSE, FALSE, 4);
    app.nextBtn = gtk_button_new_with_label("Próxima ›");
    addClass(app.nextBtn, "btn-dark");
    g_signal_connect_swapped(app.nextBtn, "clicked", G_CALLBACK(onNextClicked), &app);
    gtk_box_pack_start(GTK_BOX(paginationRow), app.nextBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(homeContent), paginationRow, FALSE, FALSE, 0);

    gtk_stack_add_named(GTK_STACK(app.mainStack), homeScroll, "home");

    // ---- Downloads page ----
    GtkWidget* downloadsScroll = gtk_scrolled_window_new(nullptr, nullptr);
    GtkWidget* downloadsPage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(downloadsPage), 18);
    GtkWidget* downloadsTitle = makeLabel("Downloads", "section-title");
    gtk_box_pack_start(GTK_BOX(downloadsPage), downloadsTitle, FALSE, FALSE, 0);
    app.downloadsStatusLabel = makeLabel("Nenhum download ativo.", "card-title");
    gtk_box_pack_start(GTK_BOX(downloadsPage), app.downloadsStatusLabel, FALSE, FALSE, 0);
    app.downloadsProgress = gtk_progress_bar_new();
    gtk_box_pack_start(GTK_BOX(downloadsPage), app.downloadsProgress, FALSE, FALSE, 0);
    app.downloadsInfoLabel = makeLabel("", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(app.downloadsInfoLabel), TRUE);
    gtk_box_pack_start(GTK_BOX(downloadsPage), app.downloadsInfoLabel, FALSE, FALSE, 0);
    GtkWidget* historyTitle = makeLabel("Histórico recente", "section-title");
    gtk_box_pack_start(GTK_BOX(downloadsPage), historyTitle, FALSE, FALSE, 0);
    app.downloadsHistory = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.downloadsHistory), GTK_SELECTION_NONE);
    gtk_box_pack_start(GTK_BOX(downloadsPage), app.downloadsHistory, TRUE, TRUE, 0);
    gtk_container_add(GTK_CONTAINER(downloadsScroll), downloadsPage);
    gtk_stack_add_named(GTK_STACK(app.mainStack), downloadsScroll, "downloads");

    // ---- Library page ----
    GtkWidget* libraryPage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_container_set_border_width(GTK_CONTAINER(libraryPage), 18);
    GtkWidget* libraryHeader = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    GtkWidget* libraryTitle = makeLabel("Library", "section-title");
    gtk_box_pack_start(GTK_BOX(libraryHeader), libraryTitle, FALSE, FALSE, 0);
    GtkWidget* librarySpacer = gtk_label_new("");
    gtk_widget_set_hexpand(librarySpacer, TRUE);
    gtk_box_pack_start(GTK_BOX(libraryHeader), librarySpacer, TRUE, TRUE, 0);
    GtkWidget* libraryRefreshBtn = gtk_button_new_with_label("Atualizar");
    addClass(libraryRefreshBtn, "btn-dark");
    g_signal_connect_swapped(libraryRefreshBtn, "clicked", G_CALLBACK(onLibraryRefreshClicked), &app);
    gtk_box_pack_end(GTK_BOX(libraryHeader), libraryRefreshBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(libraryPage), libraryHeader, FALSE, FALSE, 0);
    app.libraryFolderLabel = makeLabel(app.settings.downloadFolder, "dim-label");
    gtk_box_pack_start(GTK_BOX(libraryPage), app.libraryFolderLabel, FALSE, FALSE, 0);
    GtkWidget* libraryHint = makeLabel("Arquivos .mp4 baixados e parciais .part encontrados na pasta configurada (títulos vêm do info.json quando disponível).", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(libraryHint), TRUE);
    gtk_box_pack_start(GTK_BOX(libraryPage), libraryHint, FALSE, FALSE, 0);
    app.libraryList = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.libraryList), GTK_SELECTION_NONE);
    GtkWidget* libraryScroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_container_add(GTK_CONTAINER(libraryScroll), app.libraryList);
    gtk_box_pack_start(GTK_BOX(libraryPage), libraryScroll, TRUE, TRUE, 0);
    gtk_stack_add_named(GTK_STACK(app.mainStack), libraryPage, "library");

    // ---- Favorites / Watch later pages (sidebar) ----
    auto addSimpleListPage = [&](const char* pageName, const char* titleText, GtkWidget** flowOut,
                                 GtkWidget** emptyOut) {
        GtkWidget* scroll = gtk_scrolled_window_new(nullptr, nullptr);
        gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll), GTK_POLICY_NEVER,
                                         GTK_POLICY_AUTOMATIC);
        GtkWidget* page = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
        gtk_container_set_border_width(GTK_CONTAINER(page), 18);
        GtkWidget* title = makeLabel(titleText, "section-title");
        gtk_box_pack_start(GTK_BOX(page), title, FALSE, FALSE, 0);
        GtkWidget* flow = gtk_flow_box_new();
        gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(flow), GTK_SELECTION_NONE);
        gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(flow), TRUE);
        gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(flow), 1);
        gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(flow), 4);
        gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(flow), 10);
        gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(flow), 10);
        gtk_box_pack_start(GTK_BOX(page), flow, FALSE, FALSE, 0);
        GtkWidget* empty = makeLabel(
            "Nada aqui ainda. Use Favoritar ou Assistir mais tarde na tela de detalhes de um título.",
            "dim-label");
        gtk_label_set_line_wrap(GTK_LABEL(empty), TRUE);
        gtk_box_pack_start(GTK_BOX(page), empty, FALSE, FALSE, 0);
        gtk_container_add(GTK_CONTAINER(scroll), page);
        gtk_stack_add_named(GTK_STACK(app.mainStack), scroll, pageName);
        *flowOut = flow;
        *emptyOut = empty;
    };
    addSimpleListPage("favorites", "Favoritos", &app.favoritesFlowBox, &app.favoritesEmptyLabel);
    addSimpleListPage("watchlater", "Assistir mais tarde", &app.watchLaterFlowBox,
                      &app.watchLaterEmptyLabel);

    // ---- Settings page ----
    GtkWidget* settingsScroll = gtk_scrolled_window_new(nullptr, nullptr);
    GtkWidget* settingsPage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(settingsPage), 18);
    GtkWidget* settingsTitle = makeLabel("Settings", "section-title");
    gtk_box_pack_start(GTK_BOX(settingsPage), settingsTitle, FALSE, FALSE, 0);
    GtkWidget* settingsFolderLabel = makeLabel("Pasta de download", "card-title");
    gtk_box_pack_start(GTK_BOX(settingsPage), settingsFolderLabel, FALSE, FALSE, 0);
    GtkWidget* settingsFolderRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app.settingsFolderEntry = gtk_entry_new();
    gtk_entry_set_text(GTK_ENTRY(app.settingsFolderEntry), app.settings.downloadFolder.c_str());
    gtk_widget_set_hexpand(app.settingsFolderEntry, TRUE);
    g_signal_connect_swapped(app.settingsFolderEntry, "activate", G_CALLBACK(onSettingsFolderActivate), &app);
    gtk_box_pack_start(GTK_BOX(settingsFolderRow), app.settingsFolderEntry, TRUE, TRUE, 0);
    GtkWidget* settingsSelectBtn = gtk_button_new_with_label("Selecionar...");
    addClass(settingsSelectBtn, "btn-dark");
    g_signal_connect_swapped(settingsSelectBtn, "clicked", G_CALLBACK(onSettingsSelectFolderClicked), &app);
    gtk_box_pack_start(GTK_BOX(settingsFolderRow), settingsSelectBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(settingsPage), settingsFolderRow, FALSE, FALSE, 0);
    app.settingsSubfoldersCheck = gtk_check_button_new_with_label("Criar subpastas automaticamente");
    gtk_toggle_button_set_active(GTK_TOGGLE_BUTTON(app.settingsSubfoldersCheck),
                                 app.settings.createSubfolders ? TRUE : FALSE);
    g_signal_connect_swapped(app.settingsSubfoldersCheck, "toggled", G_CALLBACK(onSettingsSubfoldersToggled), &app);
    gtk_box_pack_start(GTK_BOX(settingsPage), app.settingsSubfoldersCheck, FALSE, FALSE, 0);
    GtkWidget* accentLabel = makeLabel("Cor de destaque (botões, selos e progresso)", "card-title");
    gtk_box_pack_start(GTK_BOX(settingsPage), accentLabel, FALSE, FALSE, 0);
    GtkWidget* accentRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app.settingsAccentButton = gtk_color_button_new();
    {
        int red = 229, green = 9, blue = 20;
        parseHexColor(app.settings.accentColor, red, green, blue);
        GdkRGBA rgba;
        rgba.red = red / 255.0;
        rgba.green = green / 255.0;
        rgba.blue = blue / 255.0;
        rgba.alpha = 1.0;
        gtk_color_chooser_set_rgba(GTK_COLOR_CHOOSER(app.settingsAccentButton), &rgba);
    }
    gtk_color_button_set_title(GTK_COLOR_BUTTON(app.settingsAccentButton),
                               "Escolher cor de destaque");
    g_signal_connect(app.settingsAccentButton, "color-set",
                     G_CALLBACK(onSettingsAccentColorSet), &app);
    gtk_box_pack_start(GTK_BOX(accentRow), app.settingsAccentButton, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(settingsPage), accentRow, FALSE, FALSE, 0);
    GtkWidget* accentHint = makeLabel("A cor é aplicada na hora e salva no config.txt. O item ativo da sidebar usa texto branco, sem vermelho e sem sombra.", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(accentHint), TRUE);
    gtk_box_pack_start(GTK_BOX(settingsPage), accentHint, FALSE, FALSE, 0);
    GtkWidget* settingsHint = makeLabel("Filme: <pasta>/<Título do filme>/<arquivo>.mp4 · Série: <pasta>/<Série>/Temporada N/<arquivo>.mp4. As configurações são salvas em ~/.config/saimotv-downloader/config.txt.", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(settingsHint), TRUE);
    gtk_box_pack_start(GTK_BOX(settingsPage), settingsHint, FALSE, FALSE, 0);
    app.settingsStatusLabel = makeLabel("", "dim-label");
    gtk_box_pack_start(GTK_BOX(settingsPage), app.settingsStatusLabel, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(settingsScroll), settingsPage);
    gtk_stack_add_named(GTK_STACK(app.mainStack), settingsScroll, "settings");

    // ---- Detail page (filme/série) ----
    GtkWidget* seriesScroll = gtk_scrolled_window_new(nullptr, nullptr);
    GtkWidget* seriesPage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 12);
    gtk_container_set_border_width(GTK_CONTAINER(seriesPage), 16);
    GtkWidget* seriesHead = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    GtkWidget* backBtn = gtk_button_new_with_label("‹ Voltar");
    addClass(backBtn, "btn-dark");
    g_signal_connect_swapped(backBtn, "clicked", G_CALLBACK(onBackClicked), &app);
    gtk_box_pack_start(GTK_BOX(seriesHead), backBtn, FALSE, FALSE, 0);
    app.seriesBreadcrumbLabel = makeLabel("", "dim-label");
    gtk_label_set_xalign(GTK_LABEL(app.seriesBreadcrumbLabel), 0.0f);
    gtk_widget_set_hexpand(app.seriesBreadcrumbLabel, TRUE);
    gtk_box_pack_start(GTK_BOX(seriesHead), app.seriesBreadcrumbLabel, TRUE, TRUE, 0);
    gtk_box_pack_start(GTK_BOX(seriesPage), seriesHead, FALSE, FALSE, 0);

    GtkWidget* detailBody = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 16);
    gtk_box_pack_start(GTK_BOX(seriesPage), detailBody, TRUE, TRUE, 0);

    GtkWidget* detailMain = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_hexpand(detailMain, TRUE);
    gtk_box_pack_start(GTK_BOX(detailBody), detailMain, TRUE, TRUE, 0);

    GtkWidget* detailTop = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_box_pack_start(GTK_BOX(detailMain), detailTop, FALSE, FALSE, 0);
    GtkWidget* posterOverlay = gtk_overlay_new();
    gtk_widget_set_size_request(posterOverlay, 170, 255);
    gtk_widget_set_valign(posterOverlay, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(detailTop), posterOverlay, FALSE, FALSE, 0);
    app.seriesPoster = gtk_image_new();
    addClass(app.seriesPoster, "card-image");
    gtk_widget_set_size_request(app.seriesPoster, 170, 255);
    gtk_container_add(GTK_CONTAINER(posterOverlay), app.seriesPoster);
    setImagePlaceholder(app.seriesPoster);
    app.seriesTypeBadge = makeTypeBadge("Série");
    gtk_overlay_add_overlay(GTK_OVERLAY(posterOverlay), app.seriesTypeBadge);

    GtkWidget* detailInfo = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_widget_set_hexpand(detailInfo, TRUE);
    gtk_box_pack_start(GTK_BOX(detailTop), detailInfo, TRUE, TRUE, 0);
    app.seriesTitleLabel = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app.seriesTitleLabel), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(app.seriesTitleLabel), TRUE);
    gtk_box_pack_start(GTK_BOX(detailInfo), app.seriesTitleLabel, FALSE, FALSE, 0);
    app.seriesMetaLabel = makeLabel("", "hero-sub");
    gtk_label_set_line_wrap(GTK_LABEL(app.seriesMetaLabel), TRUE);
    gtk_box_pack_start(GTK_BOX(detailInfo), app.seriesMetaLabel, FALSE, FALSE, 0);
    app.seriesSynopsisLabel = makeLabel("", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(app.seriesSynopsisLabel), TRUE);
    gtk_box_pack_start(GTK_BOX(detailInfo), app.seriesSynopsisLabel, FALSE, FALSE, 0);

    GtkWidget* detailButtons = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    app.detailDownloadBtn = gtk_button_new_with_label("⬇ Baixar temporada");
    addClass(app.detailDownloadBtn, "btn-primary");
    g_signal_connect_swapped(app.detailDownloadBtn, "clicked", G_CALLBACK(onDetailDownloadClicked), &app);
    gtk_box_pack_start(GTK_BOX(detailButtons), app.detailDownloadBtn, FALSE, FALSE, 0);
    app.detailWatchBtn = gtk_button_new_with_label("▶ Assistir");
    addClass(app.detailWatchBtn, "btn-dark");
    g_signal_connect_swapped(app.detailWatchBtn, "clicked", G_CALLBACK(onDetailWatchClicked), &app);
    gtk_box_pack_start(GTK_BOX(detailButtons), app.detailWatchBtn, FALSE, FALSE, 0);
    app.detailFavBtn = gtk_button_new_with_label("☆ Favoritar");
    addClass(app.detailFavBtn, "btn-dark");
    g_signal_connect_swapped(app.detailFavBtn, "clicked", G_CALLBACK(onDetailFavClicked), &app);
    gtk_box_pack_start(GTK_BOX(detailButtons), app.detailFavBtn, FALSE, FALSE, 0);
    app.detailLaterBtn = gtk_button_new_with_label("+ Assistir mais tarde");
    addClass(app.detailLaterBtn, "btn-dark");
    g_signal_connect_swapped(app.detailLaterBtn, "clicked", G_CALLBACK(onDetailLaterClicked), &app);
    gtk_box_pack_start(GTK_BOX(detailButtons), app.detailLaterBtn, FALSE, FALSE, 0);
    gtk_box_pack_start(GTK_BOX(detailInfo), detailButtons, FALSE, FALSE, 0);

    app.detailSeasonRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    {
        GtkWidget* seasonLabel = makeLabel("Temporada:", "card-title");
        gtk_box_pack_start(GTK_BOX(app.detailSeasonRow), seasonLabel, FALSE, FALSE, 0);
        app.seasonCombo = gtk_combo_box_text_new();
        g_signal_connect(app.seasonCombo, "changed", G_CALLBACK(onSeasonChanged), &app);
        gtk_box_pack_start(GTK_BOX(app.detailSeasonRow), app.seasonCombo, FALSE, FALSE, 0);
    }
    gtk_box_pack_start(GTK_BOX(detailInfo), app.detailSeasonRow, FALSE, FALSE, 0);

    app.episodesTitleLabel = makeLabel("Episódios", "section-title");
    gtk_box_pack_start(GTK_BOX(detailMain), app.episodesTitleLabel, FALSE, FALSE, 0);
    app.episodesList = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.episodesList), GTK_SELECTION_NONE);
    app.episodesScroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(app.episodesScroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(app.episodesScroll), app.episodesList);
    gtk_box_pack_start(GTK_BOX(detailMain), app.episodesScroll, TRUE, TRUE, 0);

    GtkWidget* detailSide = gtk_box_new(GTK_ORIENTATION_VERTICAL, 10);
    gtk_widget_set_size_request(detailSide, 330, -1);
    gtk_widget_set_valign(detailSide, GTK_ALIGN_START);
    gtk_box_pack_start(GTK_BOX(detailBody), detailSide, FALSE, FALSE, 0);
    GtkWidget* trailerTitle = makeLabel("Trailer Oficial", "section-title");
    gtk_box_pack_start(GTK_BOX(detailSide), trailerTitle, FALSE, FALSE, 0);
    GtkWidget* trailerOverlay = gtk_overlay_new();
    gtk_widget_set_size_request(trailerOverlay, 300, 169);
    gtk_box_pack_start(GTK_BOX(detailSide), trailerOverlay, FALSE, FALSE, 0);
    app.trailerImage = gtk_image_new();
    addClass(app.trailerImage, "card-image");
    gtk_widget_set_size_request(app.trailerImage, 300, 169);
    setImagePlaceholder(app.trailerImage);
    gtk_container_add(GTK_CONTAINER(trailerOverlay), app.trailerImage);
    GtkWidget* trailerPlayBtn = gtk_button_new_with_label("▶");
    addClass(trailerPlayBtn, "trailer-play");
    gtk_widget_set_halign(trailerPlayBtn, GTK_ALIGN_CENTER);
    gtk_widget_set_valign(trailerPlayBtn, GTK_ALIGN_CENTER);
    g_signal_connect_swapped(trailerPlayBtn, "clicked", G_CALLBACK(onDetailWatchClicked), &app);
    gtk_overlay_add_overlay(GTK_OVERLAY(trailerOverlay), trailerPlayBtn);
    GtkWidget* trailerCaption = makeLabel("Assista ao Trailer", "hero-sub");
    gtk_widget_set_halign(trailerCaption, GTK_ALIGN_START);
    gtk_widget_set_valign(trailerCaption, GTK_ALIGN_END);
    gtk_widget_set_margin_start(trailerCaption, 10);
    gtk_widget_set_margin_bottom(trailerCaption, 10);
    gtk_overlay_add_overlay(GTK_OVERLAY(trailerOverlay), trailerCaption);

    GtkWidget* fichaBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    addClass(fichaBox, "ficha-box");
    gtk_box_pack_start(GTK_BOX(detailSide), fichaBox, FALSE, FALSE, 0);
    GtkWidget* fichaTitle = makeLabel("Ficha Técnica", "section-title");
    gtk_box_pack_start(GTK_BOX(fichaBox), fichaTitle, FALSE, FALSE, 0);
    app.fichaLabel = makeLabel("", "hero-sub");
    gtk_label_set_line_wrap(GTK_LABEL(app.fichaLabel), TRUE);
    gtk_box_pack_start(GTK_BOX(fichaBox), app.fichaLabel, FALSE, FALSE, 0);

    app.seriesCastBox = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(detailSide), app.seriesCastBox, FALSE, FALSE, 0);

    gtk_container_add(GTK_CONTAINER(seriesScroll), seriesPage);
    gtk_stack_add_named(GTK_STACK(app.mainStack), seriesScroll, "series");

    showMainPage(&app, "home");
    updateTabButtons(&app);
    updateHero(&app);

    // Info + status bar
    app.infoLabel = makeLabel("", "info-text");
    gtk_label_set_line_wrap(GTK_LABEL(app.infoLabel), TRUE);
    gtk_label_set_selectable(GTK_LABEL(app.infoLabel), TRUE);
    gtk_widget_set_margin_start(app.infoLabel, 14);
    gtk_widget_set_margin_end(app.infoLabel, 14);
    gtk_widget_set_no_show_all(app.infoLabel, TRUE);
    gtk_box_pack_start(GTK_BOX(rootBox), app.infoLabel, FALSE, FALSE, 0);

    GtkWidget* statusBar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    addClass(statusBar, "status-bar");
    app.statusIcon = gtk_label_new("✓");
    addClass(app.statusIcon, "status-ok");
    gtk_box_pack_start(GTK_BOX(statusBar), app.statusIcon, FALSE, FALSE, 0);
    app.statusLabel = makeLabel("Pronto", "status-text");
    gtk_label_set_ellipsize(GTK_LABEL(app.statusLabel), PANGO_ELLIPSIZE_END);
    gtk_widget_set_hexpand(app.statusLabel, TRUE);
    gtk_box_pack_start(GTK_BOX(statusBar), app.statusLabel, TRUE, TRUE, 0);
    app.progress = gtk_progress_bar_new();
    gtk_widget_set_size_request(app.progress, 200, -1);
    gtk_box_pack_end(GTK_BOX(statusBar), app.progress, FALSE, FALSE, 0);
    app.speedLabel = makeLabel("", "speed-text");
    gtk_box_pack_end(GTK_BOX(statusBar), app.speedLabel, FALSE, FALSE, 8);
    gtk_box_pack_start(GTK_BOX(rootBox), statusBar, FALSE, FALSE, 0);

    // Popover de filtros
    app.filterPopover = gtk_popover_new(app.filterBtn);
    gtk_popover_set_position(GTK_POPOVER(app.filterPopover), GTK_POS_BOTTOM);
    GtkWidget* filterBox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_container_set_border_width(GTK_CONTAINER(filterBox), 14);
    gtk_widget_set_size_request(filterBox, 320, -1);
    GtkWidget* filterTitle = makeLabel("Filtros", "section-title");
    gtk_box_pack_start(GTK_BOX(filterBox), filterTitle, FALSE, FALSE, 0);
    GtkWidget* yearLabel = makeLabel("Ano (ex.: 2024 ou 2020-2024)", "dim-label");
    gtk_box_pack_start(GTK_BOX(filterBox), yearLabel, FALSE, FALSE, 0);
    app.filterYearEntry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.filterYearEntry), "Ano ou faixa de anos");
    gtk_box_pack_start(GTK_BOX(filterBox), app.filterYearEntry, FALSE, FALSE, 0);
    GtkWidget* genreLabel = makeLabel("Gênero", "dim-label");
    gtk_box_pack_start(GTK_BOX(filterBox), genreLabel, FALSE, FALSE, 0);
    app.filterGenreCombo = gtk_combo_box_text_new();
    gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(app.filterGenreCombo), "", "Todos os gêneros");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.filterGenreCombo), 0);
    gtk_box_pack_start(GTK_BOX(filterBox), app.filterGenreCombo, FALSE, FALSE, 0);
    GtkWidget* actorLabel = makeLabel("Atores", "dim-label");
    gtk_box_pack_start(GTK_BOX(filterBox), actorLabel, FALSE, FALSE, 0);
    app.filterActorEntry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.filterActorEntry), "Nome do ator ou atriz");
    gtk_box_pack_start(GTK_BOX(filterBox), app.filterActorEntry, FALSE, FALSE, 0);
    GtkWidget* actorHint = makeLabel("Séries por ator: elenco via TVmaze (api.tvmaze.com, gratuita e sem cadastro). Filmes e demais filtros usam as páginas do site (primeiros 30 itens do conjunto atual).", "dim-label");
    gtk_label_set_line_wrap(GTK_LABEL(actorHint), TRUE);
    gtk_box_pack_start(GTK_BOX(filterBox), actorHint, FALSE, FALSE, 0);
    GtkWidget* subgenreLabel = makeLabel("Subgênero (palavra de um gênero da página do título)", "dim-label");
    gtk_box_pack_start(GTK_BOX(filterBox), subgenreLabel, FALSE, FALSE, 0);
    app.filterSubgenreEntry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.filterSubgenreEntry), "Ex.: suspense, romance, crime");
    gtk_box_pack_start(GTK_BOX(filterBox), app.filterSubgenreEntry, FALSE, FALSE, 0);
    GtkWidget* directorLabel = makeLabel("Diretor", "dim-label");
    gtk_box_pack_start(GTK_BOX(filterBox), directorLabel, FALSE, FALSE, 0);
    app.filterDirectorEntry = gtk_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.filterDirectorEntry), "Nome do diretor");
    gtk_box_pack_start(GTK_BOX(filterBox), app.filterDirectorEntry, FALSE, FALSE, 0);
    GtkWidget* filterApplyBtn = gtk_button_new_with_label("Aplicar filtros");
    addClass(filterApplyBtn, "btn-primary");
    g_signal_connect_swapped(filterApplyBtn, "clicked", G_CALLBACK(onFilterApplyClicked), &app);
    gtk_box_pack_start(GTK_BOX(filterBox), filterApplyBtn, FALSE, FALSE, 0);
    GtkWidget* filterClearBtn = gtk_button_new_with_label("Limpar filtros");
    addClass(filterClearBtn, "btn-dark");
    g_signal_connect_swapped(filterClearBtn, "clicked", G_CALLBACK(onFilterClearClicked), &app);
    gtk_box_pack_start(GTK_BOX(filterBox), filterClearBtn, FALSE, FALSE, 0);
    gtk_container_add(GTK_CONTAINER(app.filterPopover), filterBox);
    gtk_widget_show_all(app.filterPopover);

    refreshLibrary(&app);

    g_timeout_add(120, onTimer, &app);

    gtk_widget_show_all(app.window);
    gtk_widget_set_visible(app.infoLabel, FALSE);
    refreshListing(&app);
    gtk_main();
    curl_global_cleanup();
    return 0;
}
