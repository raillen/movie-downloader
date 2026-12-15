#include <gtk/gtk.h>
#include <curl/curl.h>

#include <algorithm>
#include <cctype>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <functional>
#include <map>
#include <mutex>
#include <set>
#include <string>
#include <sys/stat.h>
#include <thread>
#ifdef _WIN32
#include <io.h>
#include <windows.h>
#else
#include <unistd.h>
#endif
#include <vector>

namespace {

const char* kBase = "https://saimotv.com";
const char* kUserAgent =
    "Mozilla/5.0 (X11; Linux x86_64) AppleWebKit/537.36 (KHTML, like Gecko) "
    "Chrome/120.0 Safari/537.36";

const int kPosterW = 130;
const int kPosterH = 195;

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

enum class TaskKind { None, List, Series, Download };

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
    std::string poster;
    std::string detailTitle;
    std::string detailMeta;
    std::vector<Item> items;
    std::vector<Episode> episodes;

    void reset() {
        kind = TaskKind::None;
        active = true;
        done = false;
        ok = false;
        progress = -1.0;
        status.clear();
        info.clear();
        message.clear();
        poster.clear();
        detailTitle.clear();
        detailMeta.clear();
        items.clear();
        episodes.clear();
    }
};

struct App {
    GtkWidget* window = nullptr;
    GtkWidget* searchEntry = nullptr;
    GtkWidget* typeCombo = nullptr;
    GtkWidget* listView = nullptr;
    GtkWidget* flowBox = nullptr;
    GtkWidget* viewStack = nullptr;
    GtkWidget* mainStack = nullptr;
    GtkWidget* statusLabel = nullptr;
    GtkWidget* infoLabel = nullptr;
    GtkWidget* progress = nullptr;
    GtkWidget* prevBtn = nullptr;
    GtkWidget* nextBtn = nullptr;
    GtkWidget* pageLabel = nullptr;
    GtkWidget* downloadBtn = nullptr;
    GtkWidget* searchBtn = nullptr;
    GtkWidget* listBtn = nullptr;
    GtkWidget* viewBtn = nullptr;

    GtkWidget* seriesPoster = nullptr;
    GtkWidget* seriesTitleLabel = nullptr;
    GtkWidget* seriesMetaLabel = nullptr;
    GtkWidget* seasonCombo = nullptr;
    GtkWidget* episodesList = nullptr;
    GtkWidget* episodesScroll = nullptr;

    GtkListStore* listStore = nullptr;

    std::vector<Item> items;
    int page = 1;
    int kind = 0;  // 0 = filmes, 1 = series

    std::string selectedTitle;
    std::string selectedType;
    std::string selectedUrl;
    std::string selectedPoster;

    bool busy = false;
    bool posterView = false;
    bool inSeriesPage = false;

    Item currentSeries;
    std::string seriesTitle;
    std::string seriesMeta;
    std::string seriesPosterUrl;
    std::vector<Episode> seriesEpisodes;
    std::vector<int> seasons;
    bool updatingSeasons = false;

    Task task;
};

// ---------- small text helpers ----------

std::string toLower(std::string s) {
    for (char& c : s) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return s;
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
            for (size_t k = 1; k < ent.size(); ++k) {
                char c = ent[k];
                if (c == 'x' || c == 'X') code = std::strtol(ent.c_str() + k + 1, nullptr, 16);
                else code = std::strtol(ent.c_str() + 1, nullptr, 10);
                break;
            }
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
    return decodeEntities(out);
}

std::string trim(const std::string& s) {
    size_t a = 0, b = s.size();
    while (a < b && std::isspace(static_cast<unsigned char>(s[a]))) ++a;
    while (b > a && std::isspace(static_cast<unsigned char>(s[b - 1]))) --b;
    return s.substr(a, b - a);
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
    for (size_t i = p; i > 0; --i) {
        if (block[i] == '<') {
            size_t j = i + 1;
            while (j < block.size() && (std::isalnum(static_cast<unsigned char>(block[j])) || block[j] == '-')) ++j;
            tag = block.substr(i + 1, j - i - 1);
            break;
        }
    }
    if (tag.empty()) return "";
    size_t close = block.find("</" + tag + ">", open);
    if (close == std::string::npos) return "";
    return trim(stripTags(block.substr(open + 1, close - open - 1)));
}

std::string sanitizeFileName(std::string s) {
    for (char& c : s) {
        if (c == '/' || c == '\\' || c == ':' || c == '*' || c == '?' || c == '"' ||
            c == '<' || c == '>' || c == '|' || c == '\n' || c == '\r' || c == '\t') {
            c = '_';
        }
    }
    s = trim(s);
    if (s.empty()) s = "video";
    return s;
}

std::string dirName(const std::string& path) {
    size_t p = path.find_last_of('/');
    return p == std::string::npos ? "." : path.substr(0, p);
}

std::string baseName(const std::string& path) {
    size_t p = path.find_last_of('/');
    return p == std::string::npos ? path : path.substr(p + 1);
}

std::string stripExtension(const std::string& name) {
    size_t p = name.find_last_of('.');
    return p == std::string::npos ? name : name.substr(0, p);
}

// ---------- HTTP ----------

// No Windows o bundle de CAs vai junto do executável (etc/ssl/certs/ca-bundle.crt).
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

long long fileSizeOf(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0 ? static_cast<long long>(st.st_size) : -1;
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
    std::lock_guard<std::mutex> lock(ctx->task->m);
    if (total > 0) ctx->task->progress = now / total;
    ctx->task->status = "Baixando...";
    ctx->task->info = "Arquivo: " + ctx->fileName + "\nPasta: " + ctx->folder + "\n" +
                      line + " · " + ctx->source;
    return 0;
}

size_t writeFileCb(char* ptr, size_t size, size_t nmemb, void* userdata) {
    return std::fwrite(ptr, size, nmemb, static_cast<FILE*>(userdata)) * size;
}

bool tryDownloadOnce(const std::string& url, const std::string& path, long long offset, Task& task,
                     const std::string& sourceLabel, std::string& err, long& httpCode) {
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
    if (ctx.fileName.size() > 5 && ctx.fileName.compare(ctx.fileName.size() - 5, 5, ".part") == 0) {
        ctx.fileName.resize(ctx.fileName.size() - 5);
    }
    ctx.folder = dirName(path);
    ctx.source = sourceLabel;
    curl_easy_setopt(curl, CURLOPT_URL, url.c_str());
    curl_easy_setopt(curl, CURLOPT_FOLLOWLOCATION, 1L);
    curl_easy_setopt(curl, CURLOPT_MAXREDIRS, 10L);
    curl_easy_setopt(curl, CURLOPT_USERAGENT, kUserAgent);
    if (offset > 0) {
        curl_easy_setopt(curl, CURLOPT_RESUME_FROM_LARGE, static_cast<curl_off_t>(offset));
    }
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

// Continua a partir de um arquivo .part existente (Range/206). Em falha de rede o
// parcial é preservado para a próxima tentativa.
bool httpDownload(const std::string& url, const std::string& path, Task& task,
                  const std::string& sourceLabel, std::string& err) {
    long long existing = fileSizeOf(path);
    if (existing < 0) existing = 0;
    long code = 0;
    if (tryDownloadOnce(url, path, existing, task, sourceLabel, err, code)) return true;
    if (existing > 0) {
        if (code == 416) return true;  // o .part já estava completo
        if (code == 200) {
            {
                std::lock_guard<std::mutex> lock(task.m);
                task.progress = 0.0;
            }
            bool ok = tryDownloadOnce(url, path, 0, task, sourceLabel, err, code);
            return ok && code < 400;
        }
        if (code >= 400) {
            // corpo de erro HTTP não faz parte do vídeo
            if (!truncateFile(path, existing)) {
                std::remove(path.c_str());
            }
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
        if (imgPos != std::string::npos) {
            it.poster = findAttr(block.substr(imgPos, 400), "src");
        }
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
            if (open != std::string::npos && close != std::string::npos) {
                ep.version = trim(stripTags(html.substr(open + 1, close - open - 1)));
            }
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
            if (c == '"' || c == '\'' || c == '<' || c == '>' || c == '\\' ||
                std::isspace(c) || c == ')' || c == '(') {
                break;
            }
            ++e;
        }
        std::string url = html.substr(p, e - p);
        pos = e > p ? e : p + 4;
        if (url.find(".mp4") == std::string::npos) continue;
        while (!url.empty() && (url.back() == '.' || url.back() == ',' || url.back() == ';')) url.pop_back();
        if (seen.insert(url).second) out.push_back(url);
    }
    return out;
}

std::string prettifySlug(std::string slug) {
    if (slug.size() > 5 && slug[slug.size() - 5] == '-' &&
        std::all_of(slug.end() - 4, slug.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
        slug.resize(slug.size() - 5);
    }
    for (char& c : slug) {
        if (c == '-') c = ' ';
    }
    if (!slug.empty()) slug[0] = static_cast<char>(std::toupper(static_cast<unsigned char>(slug[0])));
    return slug;
}

std::string lastPathSegment(const std::string& url) {
    size_t p = url.find('/', std::string("https://").size());
    if (p == std::string::npos) return "";
    return url.substr(p);
}

// ---------- poster image loader (main-thread queue, curl in workers) ----------

std::map<std::string, GdkPixbuf*> g_posterCache;
std::deque<std::pair<GtkWidget*, std::string>> g_imgQueue;
int g_imgActive = 0;
std::deque<std::pair<GtkWidget*, std::string>> g_detailQueue;
int g_detailActive = 0;

GdkPixbuf* makeThumb(const GdkPixbuf* src) {
    if (!src) return nullptr;
    return gdk_pixbuf_scale_simple(src, kPosterW, kPosterH, GDK_INTERP_BILINEAR);
}

GdkPixbuf* decodePixbuf(const std::string& data) {
    if (data.empty()) return nullptr;
    GdkPixbufLoader* loader = gdk_pixbuf_loader_new();
    GError* err = nullptr;
    bool ok = gdk_pixbuf_loader_write(loader,
                                      reinterpret_cast<const guchar*>(data.data()),
                                      data.size(), &err) != FALSE &&
              gdk_pixbuf_loader_close(loader, &err) != FALSE;
    if (err) g_error_free(err);
    GdkPixbuf* pb = ok ? gdk_pixbuf_loader_get_pixbuf(loader) : nullptr;
    if (pb) g_object_ref(pb);
    g_object_unref(loader);
    return pb;
}

struct ImgJobDone {
    GtkWidget* image;
    std::string url;
    std::string data;
};

void launchNextImage();
void launchNextDetail();

gboolean onImgJobDone(gpointer p) {
    auto* d = static_cast<ImgJobDone*>(p);
    GdkPixbuf* pb = decodePixbuf(d->data);
    if (pb) {
        GdkPixbuf* thumb = makeThumb(pb);
        g_object_unref(pb);
        if (thumb) {
            auto it = g_posterCache.find(d->url);
            if (it == g_posterCache.end()) {
                g_posterCache[d->url] = g_object_ref(thumb);
            }
            if (GTK_IS_IMAGE(d->image)) {
                gtk_image_set_from_pixbuf(GTK_IMAGE(d->image), g_posterCache[d->url]);
            }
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
        auto job = g_imgQueue.front();
        g_imgQueue.pop_front();
        ++g_imgActive;
        std::thread([job]() {
            std::string data, err;
            httpGet(job.second, data, err);
            auto* done = new ImgJobDone{job.first, job.second, std::move(data)};
            g_idle_add(onImgJobDone, done);
        }).detach();
    }
}

void requestImage(GtkWidget* image, const std::string& url) {
    if (!image || url.empty()) return;
    auto it = g_posterCache.find(url);
    if (it != g_posterCache.end()) {
        if (GTK_IS_IMAGE(image)) gtk_image_set_from_pixbuf(GTK_IMAGE(image), it->second);
        return;
    }
    g_object_ref(image);
    g_imgQueue.push_back({image, url});
    launchNextImage();
}

struct DetailJobDone {
    GtkWidget* image;
    std::string poster;
};

gboolean onDetailJobDone(gpointer p) {
    auto* d = static_cast<DetailJobDone*>(p);
    --g_detailActive;
    if (!d->poster.empty()) {
        requestImage(d->image, d->poster);
    }
    if (d->image) g_object_unref(d->image);
    delete d;
    launchNextDetail();
    return G_SOURCE_REMOVE;
}

void launchNextDetail() {
    while (g_detailActive < 4 && !g_detailQueue.empty()) {
        auto job = g_detailQueue.front();
        g_detailQueue.pop_front();
        ++g_detailActive;
        std::thread([job]() {
            std::string html, err, poster;
            if (httpGet(job.second, html, err)) poster = extractPoster(html);
            auto* done = new DetailJobDone{job.first, poster};
            g_idle_add(onDetailJobDone, done);
        }).detach();
    }
}

void requestItemImage(GtkWidget* image, const std::string& poster, const std::string& pageUrl) {
    if (!image) return;
    if (!poster.empty()) {
        requestImage(image, poster);
        return;
    }
    if (pageUrl.empty()) return;
    g_object_ref(image);
    g_detailQueue.push_back({image, pageUrl});
    launchNextDetail();
}

void clearImageQueue() {
    for (auto& j : g_imgQueue) {
        if (j.first) g_object_unref(j.first);
    }
    g_imgQueue.clear();
}

void clearDetailQueue() {
    for (auto& j : g_detailQueue) {
        if (j.first) g_object_unref(j.first);
    }
    g_detailQueue.clear();
}

// ---------- workers ----------

struct ListResult {
    bool ok = false;
    std::string message;
    std::vector<Item> items;
};

ListResult fetchListing(int kind, int page) {
    ListResult res;
    std::string base = kind == 0 ? "/filmes" : "/series";
    std::string url = std::string(kBase) + base;
    if (page > 1) url += "/pagina/" + std::to_string(page);
    std::string html, err;
    if (!httpGet(url, html, err)) {
        res.message = "Erro ao listar: " + err;
        return res;
    }
    res.items = parseCards(html);
    res.ok = true;
    if (res.items.empty()) res.message = "Nenhum título encontrado nesta página.";
    return res;
}

ListResult searchTitles(const std::string& query, Task& task) {
    ListResult res;
    std::string norm = toLower(stripAccents(trim(query)));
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
                std::all_of(slug.end() - 4, slug.end(), [](char c) { return std::isdigit(static_cast<unsigned char>(c)); })) {
                year = slug.substr(slug.size() - 4);
            }
            it.title = prettifySlug(slug);
            it.meta = year.empty() ? "" : year;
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

bool savePosterFile(const std::string& url, const std::string& path) {
    std::string data, err;
    if (!httpGet(url, data, err) || data.empty()) return false;
    FILE* f = std::fopen(path.c_str(), "wb");
    if (!f) return false;
    size_t written = std::fwrite(data.data(), 1, data.size(), f);
    std::fclose(f);
    return written == data.size();
}

void runDownload(Task& task, const std::string& detailUrl, const std::string& outPath,
                 const std::string& posterUrlHint, const std::string& posterNameHint) {
    const std::string fileLabel = "Arquivo: " + baseName(outPath) + "\nPasta: " + dirName(outPath) + "\n";
    {
        std::lock_guard<std::mutex> lock(task.m);
        task.status = "Buscando link do vídeo...";
        task.info = fileLabel + "Buscando link do vídeo...";
        task.progress = -1.0;
    }
    std::string html, err;
    if (!httpGet(detailUrl, html, err)) {
        std::lock_guard<std::mutex> lock(task.m);
        task.message = "Erro ao abrir a página: " + err;
        task.info = fileLabel + "Erro ao abrir a página: " + err;
        return;
    }
    std::vector<std::string> links = extractMp4(html);
    if (links.empty()) {
        std::lock_guard<std::mutex> lock(task.m);
        task.message = "Nenhum link MP4 encontrado nesta página.";
        task.info = fileLabel + "Nenhum link MP4 encontrado.";
        return;
    }
    std::string tmp = outPath + ".part";
    std::string lastErr = "nenhuma fonte disponível";
    bool downloaded = false;
    for (size_t i = 0; i < links.size() && !downloaded; ++i) {
        std::string sourceLabel = links.size() > 1
                                      ? "fonte " + std::to_string(i + 1) + "/" +
                                            std::to_string(links.size())
                                      : "fonte única";
        for (int attempt = 0; attempt < 2; ++attempt) {
            long long have = fileSizeOf(tmp);
            if (have < 0) have = 0;
            {
                std::lock_guard<std::mutex> lock(task.m);
                task.status = have > 0 ? "Retomando download..." : "Baixando...";
                task.progress = -1.0;
                task.info = fileLabel +
                            (have > 0 ? "Retomando de " + formatSize(static_cast<double>(have)) +
                                            " · "
                                      : "") +
                            sourceLabel;
            }
            if (httpDownload(links[i], tmp, task, sourceLabel, err)) {
                if (std::rename(tmp.c_str(), outPath.c_str()) != 0) {
                    std::remove(tmp.c_str());
                    std::lock_guard<std::mutex> lock(task.m);
                    task.message = "Erro ao salvar o arquivo.";
                    task.info = fileLabel + "Erro ao salvar o arquivo.";
                    return;
                }
                downloaded = true;
                break;
            }
            lastErr = err;
            long long after = fileSizeOf(tmp);
            if (after < 0) after = 0;
            bool permanent = err.rfind("HTTP 4", 0) == 0;
            if (permanent || after <= have) break;  // sem avanço: tenta outra fonte
        }
    }
    if (!downloaded) {
        long long partial = fileSizeOf(tmp);
        if (partial < 0) partial = 0;
        std::lock_guard<std::mutex> lock(task.m);
        task.message = partial > 0
                           ? "Download interrompido (" + lastErr + "). " +
                                 formatSize(static_cast<double>(partial)) +
                                 " salvos; clique em Baixar para retomar."
                           : "Erro no download (" + lastErr + "). Verifique se o vídeo ainda está disponível no site.";
        task.info = fileLabel + "Interrompido (" + lastErr + ")" +
                    (partial > 0 ? " · parcial de " + formatSize(static_cast<double>(partial)) +
                                       " mantido para retomada"
                                 : "");
        return;
    }

    // Poster (opcional, mas baixado quando o site informa a imagem).
    std::string posterUrl = posterUrlHint.empty() ? extractPoster(html) : posterUrlHint;
    std::string posterPath;
    if (!posterUrl.empty()) {
        std::string posterName = posterNameHint.empty()
                                     ? stripExtension(baseName(outPath)) + "-poster.jpg"
                                     : posterNameHint;
        std::string candidate = dirName(outPath) + "/" + sanitizeFileName(posterName);
        if (savePosterFile(posterUrl, candidate)) posterPath = candidate;
    }

    std::lock_guard<std::mutex> lock(task.m);
    task.ok = true;
    task.progress = 1.0;
    task.status = "Concluído";
    task.message = "Salvo em " + outPath + (!posterPath.empty() ? " (+ pôster)" : "");
    task.info = fileLabel + "Concluído" +
                (!posterPath.empty() ? " · pôster: " + baseName(posterPath) : " (sem pôster)");
}

// ---------- GTK UI ----------

void setBusy(App* a, bool busy) {
    a->busy = busy;
    gtk_widget_set_sensitive(a->searchBtn, !busy);
    gtk_widget_set_sensitive(a->listBtn, !busy);
    gtk_widget_set_sensitive(a->typeCombo, !busy);
    gtk_widget_set_sensitive(a->prevBtn, !busy);
    gtk_widget_set_sensitive(a->nextBtn, !busy);
    gtk_widget_set_sensitive(a->listView, !busy);
    gtk_widget_set_sensitive(a->flowBox, !busy);
    gtk_widget_set_sensitive(a->downloadBtn, !busy && !a->inSeriesPage);
    gtk_widget_set_sensitive(a->seasonCombo, !busy);
    gtk_widget_set_sensitive(a->episodesScroll, !busy);
}

template <typename Fn>
void startTask(App* a, TaskKind kind, Fn fn) {
    if (a->busy) return;
    gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->progress), 0.0);
    gtk_label_set_text(GTK_LABEL(a->statusLabel), "");
    gtk_label_set_text(GTK_LABEL(a->infoLabel), "");
    gtk_widget_set_visible(a->infoLabel, FALSE);
    {
        std::lock_guard<std::mutex> lock(a->task.m);
        a->task.reset();
        a->task.kind = kind;
    }
    setBusy(a, true);
    std::thread([a, fn]() {
        Fn work = fn;
        work(a->task);
        std::lock_guard<std::mutex> lock(a->task.m);
        a->task.done = true;
    }).detach();
}

void clearContainer(GtkWidget* container) {
    GList* children = gtk_container_get_children(GTK_CONTAINER(container));
    for (GList* l = children; l; l = l->next) {
        gtk_widget_destroy(GTK_WIDGET(l->data));
    }
    g_list_free(children);
}

void setImagePlaceholder(GtkWidget* image) {
    gtk_image_set_from_icon_name(GTK_IMAGE(image), "image-x-generic", GTK_ICON_SIZE_DIALOG);
    gtk_image_set_pixel_size(GTK_IMAGE(image), 48);
}

GtkWidget* makePosterCard(const Item& it, int index) {
    GtkWidget* card = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_widget_set_size_request(card, kPosterW + 10, -1);

    GtkWidget* image = gtk_image_new();
    gtk_widget_set_size_request(image, kPosterW, kPosterH);
    gtk_widget_set_halign(image, GTK_ALIGN_CENTER);
    setImagePlaceholder(image);
    gtk_box_pack_start(GTK_BOX(card), image, FALSE, FALSE, 0);
    g_object_set_data(G_OBJECT(card), "poster-image", image);

    GtkWidget* title = gtk_label_new(it.title.c_str());
    gtk_label_set_max_width_chars(GTK_LABEL(title), 18);
    gtk_label_set_ellipsize(GTK_LABEL(title), PANGO_ELLIPSIZE_END);
    gtk_label_set_justify(GTK_LABEL(title), GTK_JUSTIFY_CENTER);
    gtk_label_set_line_wrap(GTK_LABEL(title), TRUE);
    gtk_label_set_lines(GTK_LABEL(title), 2);
    gtk_box_pack_start(GTK_BOX(card), title, FALSE, FALSE, 0);

    std::string metaText = it.meta.empty() ? it.type : (it.meta + " · " + it.type);
    GtkWidget* meta = gtk_label_new(metaText.c_str());
    gtk_style_context_add_class(gtk_widget_get_style_context(meta), "dim-label");
    gtk_label_set_max_width_chars(GTK_LABEL(meta), 18);
    gtk_label_set_ellipsize(GTK_LABEL(meta), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(card), meta, FALSE, FALSE, 0);

    g_object_set_data(G_OBJECT(card), "item-index", GINT_TO_POINTER(index));
    return card;
}

void populatePosterGrid(App* a) {
    clearDetailQueue();
    clearImageQueue();
    clearContainer(a->flowBox);
    for (int i = 0; i < static_cast<int>(a->items.size()); ++i) {
        const Item& it = a->items[i];
        GtkWidget* card = makePosterCard(it, i);
        gtk_flow_box_insert(GTK_FLOW_BOX(a->flowBox), card, -1);
        GtkWidget* img = GTK_WIDGET(g_object_get_data(G_OBJECT(card), "poster-image"));
        requestItemImage(img, it.poster, it.url);
    }
    gtk_widget_show_all(a->flowBox);
    if (!a->items.empty()) {
        GtkFlowBoxChild* first = gtk_flow_box_get_child_at_index(GTK_FLOW_BOX(a->flowBox), 0);
        if (first) gtk_flow_box_select_child(GTK_FLOW_BOX(a->flowBox), first);
    }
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
    populatePosterGrid(a);
    if (gtk_tree_model_iter_n_children(GTK_TREE_MODEL(a->listStore), nullptr) > 0) {
        GtkTreePath* path = gtk_tree_path_new_first();
        gtk_tree_selection_select_path(
            gtk_tree_view_get_selection(GTK_TREE_VIEW(a->listView)), path);
        gtk_tree_path_free(path);
    }
}

void updateSelectedFromItem(App* a, const Item& it) {
    a->selectedTitle = it.title;
    a->selectedType = it.type;
    a->selectedUrl = it.url;
    a->selectedPoster = it.poster;
}

void onEpisodeDownloadClicked(GtkButton* btn, gpointer data);
void onSeasonChanged(GtkComboBox* combo, gpointer data);

void populateEpisodesForSeason(App* a, int season) {
    clearContainer(a->episodesList);
    bool any = false;
    for (int i = 0; i < static_cast<int>(a->seriesEpisodes.size()); ++i) {
        const Episode& ep = a->seriesEpisodes[i];
        if (ep.season != season) continue;
        any = true;
        GtkWidget* row = gtk_list_box_row_new();
        GtkWidget* box = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
        gtk_container_set_border_width(GTK_CONTAINER(box), 4);
        GtkWidget* label = gtk_label_new(ep.label.c_str());
        gtk_label_set_xalign(GTK_LABEL(label), 0.0f);
        gtk_widget_set_hexpand(label, TRUE);
        gtk_box_pack_start(GTK_BOX(box), label, TRUE, TRUE, 0);
        GtkWidget* btn = gtk_button_new_with_label("Baixar");
        g_object_set_data(G_OBJECT(btn), "ep-index", GINT_TO_POINTER(i));
        g_signal_connect(btn, "clicked", G_CALLBACK(onEpisodeDownloadClicked), a);
        gtk_box_pack_end(GTK_BOX(box), btn, FALSE, FALSE, 0);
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
    a->seriesEpisodes.clear();
    a->seasons.clear();
    a->updatingSeasons = true;
    gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(a->seasonCombo));
    a->updatingSeasons = false;
    clearContainer(a->episodesList);

    gtk_label_set_markup(GTK_LABEL(a->seriesTitleLabel),
                         ("<span size='x-large' weight='bold'>" + escapeMarkup(item.title) + "</span>").c_str());
    gtk_label_set_text(GTK_LABEL(a->seriesMetaLabel), item.meta.c_str());
    setImagePlaceholder(a->seriesPoster);
    if (!item.poster.empty()) requestImage(a->seriesPoster, item.poster);

    gtk_stack_set_visible_child_name(GTK_STACK(a->mainStack), "series");
    gtk_widget_set_sensitive(a->downloadBtn, FALSE);
    gtk_label_set_text(GTK_LABEL(a->statusLabel), "Carregando série...");

    startTask(a, TaskKind::Series, [item](Task& task) {
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.status = "Carregando série...";
        }
        std::string html, err;
        if (!httpGet(item.url, html, err)) {
            std::lock_guard<std::mutex> lock(task.m);
            task.message = "Erro ao carregar série: " + err;
            return;
        }
        std::string href = lastPathSegment(item.url);
        auto eps = parseEpisodes(html, href);
        std::string poster = extractPoster(html);
        std::string title = findElementText(html, "page-title");
        std::string meta = findElementText(html, "detail-meta");
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = true;
        task.episodes = std::move(eps);
        task.poster = poster;
        task.detailTitle = title;
        task.detailMeta = meta;
    });
}

void onBackClicked(App* a) {
    a->inSeriesPage = false;
    gtk_stack_set_visible_child_name(GTK_STACK(a->mainStack), "catalog");
    gtk_widget_set_sensitive(a->downloadBtn, !a->busy);
    gtk_label_set_text(GTK_LABEL(a->statusLabel), "Pronto");
}

void showCatalog(App* a) {
    if (a->inSeriesPage) {
        a->inSeriesPage = false;
        gtk_stack_set_visible_child_name(GTK_STACK(a->mainStack), "catalog");
    }
}

void chooseAndDownload(App* a, const std::string& detailUrl, const std::string& suggestedName,
                       const std::string& posterHint, const std::string& posterNameHint) {
    if (a->busy) return;
    GtkWidget* dlg = gtk_file_chooser_dialog_new(
        "Salvar como", GTK_WINDOW(a->window), GTK_FILE_CHOOSER_ACTION_SAVE,
        "_Cancelar", GTK_RESPONSE_CANCEL, "_Salvar", GTK_RESPONSE_ACCEPT, nullptr);
    gtk_file_chooser_set_do_overwrite_confirmation(GTK_FILE_CHOOSER(dlg), TRUE);
    const char* home = std::getenv("HOME");
    if (!home) home = std::getenv("USERPROFILE");
    if (home) {
        std::string downloads = std::string(home) + "/Downloads";
        gtk_file_chooser_set_current_folder(GTK_FILE_CHOOSER(dlg), downloads.c_str());
    }
    gtk_file_chooser_set_current_name(GTK_FILE_CHOOSER(dlg), suggestedName.c_str());
    if (gtk_dialog_run(GTK_DIALOG(dlg)) == GTK_RESPONSE_ACCEPT) {
        char* path = gtk_file_chooser_get_filename(GTK_FILE_CHOOSER(dlg));
        std::string outPath = path ? path : "";
        g_free(path);
        if (!outPath.empty()) {
            if (outPath.size() < 4 || toLower(outPath.substr(outPath.size() - 4)) != ".mp4") {
                outPath += ".mp4";
            }
            startTask(a, TaskKind::Download, [detailUrl, outPath, posterHint, posterNameHint](Task& task) {
                runDownload(task, detailUrl, outPath, posterHint, posterNameHint);
            });
        }
    }
    gtk_widget_destroy(dlg);
}

void onEpisodeDownloadClicked(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->busy) return;
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(btn), "ep-index"));
    if (idx < 0 || idx >= static_cast<int>(a->seriesEpisodes.size())) return;
    const Episode& ep = a->seriesEpisodes[idx];
    std::string label = "T" + std::to_string(ep.season) + " E" + std::to_string(ep.number);
    if (!ep.version.empty()) label += " (" + ep.version + ")";
    std::string name = sanitizeFileName(a->seriesTitle + " - " + label) + ".mp4";
    std::string posterName = sanitizeFileName(a->seriesTitle) + "-poster.jpg";
    chooseAndDownload(a, ep.url, name, a->seriesPosterUrl, posterName);
}

void onSeasonChanged(GtkComboBox* combo, gpointer data) {
    App* a = static_cast<App*>(data);
    if (a->updatingSeasons) return;
    int idx = gtk_combo_box_get_active(combo);
    if (idx < 0 || idx >= static_cast<int>(a->seasons.size())) return;
    populateEpisodesForSeason(a, a->seasons[idx]);
}

void onDownloadClicked(App* a) {
    if (a->busy) return;
    if (a->inSeriesPage) return;
    if (a->selectedUrl.empty()) {
        gtk_label_set_text(GTK_LABEL(a->statusLabel), "Selecione um filme ou série.");
        return;
    }
    if (a->selectedType == "Série") {
        for (const auto& it : a->items) {
            if (it.url == a->selectedUrl) {
                openSeries(a, it);
                return;
            }
        }
        return;
    }
    std::string name = sanitizeFileName(a->selectedTitle) + ".mp4";
    chooseAndDownload(a, a->selectedUrl, name, "", "");
}

void onSearchClicked(App* a) {
    if (a->busy) return;
    std::string q = gtk_entry_get_text(GTK_ENTRY(a->searchEntry));
    if (trim(q).empty()) {
        gtk_label_set_text(GTK_LABEL(a->statusLabel), "Digite algo para pesquisar.");
        return;
    }
    showCatalog(a);
    gtk_label_set_text(GTK_LABEL(a->pageLabel), "Pesquisa");
    startTask(a, TaskKind::List, [q](Task& task) {
        ListResult r = searchTitles(q, task);
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = r.ok;
        task.message = r.message;
        task.items = std::move(r.items);
    });
}

void refreshListing(App* a) {
    if (a->busy) return;
    showCatalog(a);
    int kind = gtk_combo_box_get_active(GTK_COMBO_BOX(a->typeCombo));
    if (kind < 0) kind = 0;
    a->kind = kind;
    int page = a->page;
    std::string label = std::string(kind == 0 ? "Filmes" : "Séries") +
                        " - página " + std::to_string(page);
    gtk_label_set_text(GTK_LABEL(a->pageLabel), label.c_str());
    startTask(a, TaskKind::List, [kind, page](Task& task) {
        {
            std::lock_guard<std::mutex> lock(task.m);
            task.status = "Carregando lista...";
        }
        ListResult r = fetchListing(kind, page);
        std::lock_guard<std::mutex> lock(task.m);
        task.ok = r.ok;
        task.message = r.message;
        task.items = std::move(r.items);
    });
}

void onListClicked(App* a) {
    if (a->busy) return;
    a->page = 1;
    refreshListing(a);
}

void onPrevClicked(App* a) {
    if (a->busy || a->page <= 1) return;
    --a->page;
    refreshListing(a);
}

void onNextClicked(App* a) {
    if (a->busy) return;
    ++a->page;
    refreshListing(a);
}

void onListSelectionChanged(GtkTreeSelection* sel, gpointer data) {
    App* a = static_cast<App*>(data);
    GtkTreeModel* model = nullptr;
    GtkTreeIter iter;
    if (!gtk_tree_selection_get_selected(sel, &model, &iter)) return;
    gchar *title = nullptr, *type = nullptr, *url = nullptr;
    gtk_tree_model_get(model, &iter, 0, &title, 2, &type, 3, &url, -1);
    a->selectedTitle = title ? title : "";
    a->selectedType = type ? type : "";
    a->selectedUrl = url ? url : "";
    a->selectedPoster.clear();
    g_free(title);
    g_free(type);
    g_free(url);
    for (const auto& it : a->items) {
        if (it.url == a->selectedUrl) {
            a->selectedPoster = it.poster;
            break;
        }
    }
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
        onDownloadClicked(a);
    }
}

void onFlowSelectionChanged(GtkFlowBox* box, gpointer data) {
    App* a = static_cast<App*>(data);
    GList* sel = gtk_flow_box_get_selected_children(box);
    if (sel) {
        GtkFlowBoxChild* child = GTK_FLOW_BOX_CHILD(sel->data);
        int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(child), "item-index"));
        if (idx >= 0 && idx < static_cast<int>(a->items.size())) {
            updateSelectedFromItem(a, a->items[idx]);
        }
        g_list_free(sel);
    }
}

void onFlowChildActivated(GtkFlowBox*, GtkFlowBoxChild* child, gpointer data) {
    App* a = static_cast<App*>(data);
    int idx = GPOINTER_TO_INT(g_object_get_data(G_OBJECT(child), "item-index"));
    if (idx < 0 || idx >= static_cast<int>(a->items.size())) return;
    const Item& it = a->items[idx];
    if (it.type == "Série") openSeries(a, it);
}

void onViewToggle(GtkButton* btn, gpointer data) {
    App* a = static_cast<App*>(data);
    a->posterView = !a->posterView;
    gtk_stack_set_visible_child_name(GTK_STACK(a->viewStack), a->posterView ? "posters" : "list");
    gtk_button_set_label(btn, a->posterView ? "Ver: Lista" : "Ver: Pôster");
}

gboolean onTimer(gpointer data) {
    App* a = static_cast<App*>(data);
    bool active = false, done = false, ok = false;
    TaskKind kind = TaskKind::None;
    double progress = -1.0;
    std::string status, info, message, poster, detailTitle, detailMeta;
    std::vector<Item> items;
    std::vector<Episode> episodes;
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
        if (done) {
            items = a->task.items;
            episodes = a->task.episodes;
            poster = a->task.poster;
            detailTitle = a->task.detailTitle;
            detailMeta = a->task.detailMeta;
        }
    }
    if (!active) return G_SOURCE_CONTINUE;
    if (!status.empty()) gtk_label_set_text(GTK_LABEL(a->statusLabel), status.c_str());
    if (!info.empty()) {
        gtk_label_set_text(GTK_LABEL(a->infoLabel), info.c_str());
        gtk_widget_set_visible(a->infoLabel, TRUE);
    }
    if (progress >= 0.0) gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->progress), progress);
    else if (done) gtk_progress_bar_pulse(GTK_PROGRESS_BAR(a->progress));
    if (!done) return G_SOURCE_CONTINUE;

    {
        std::lock_guard<std::mutex> lock(a->task.m);
        a->task.active = false;
        a->task.done = false;
    }
    setBusy(a, false);

    if (kind == TaskKind::List) {
        if (ok) fillListStore(a, items);
    } else if (kind == TaskKind::Series) {
        if (ok) {
            if (!detailTitle.empty()) a->seriesTitle = detailTitle;
            if (!detailMeta.empty()) a->seriesMeta = detailMeta;
            if (!poster.empty()) {
                a->seriesPosterUrl = poster;
                if (a->inSeriesPage) {
                    setImagePlaceholder(a->seriesPoster);
                    requestImage(a->seriesPoster, poster);
                }
            }
            if (a->inSeriesPage) {
                gtk_label_set_markup(GTK_LABEL(a->seriesTitleLabel),
                                     ("<span size='x-large' weight='bold'>" + escapeMarkup(a->seriesTitle) + "</span>").c_str());
                gtk_label_set_text(GTK_LABEL(a->seriesMetaLabel), a->seriesMeta.c_str());
            }
            a->seriesEpisodes = episodes;
            a->seasons.clear();
            for (const auto& ep : episodes) {
                if (std::find(a->seasons.begin(), a->seasons.end(), ep.season) == a->seasons.end()) {
                    a->seasons.push_back(ep.season);
                }
            }
            std::sort(a->seasons.begin(), a->seasons.end());
            a->updatingSeasons = true;
            gtk_combo_box_text_remove_all(GTK_COMBO_BOX_TEXT(a->seasonCombo));
            for (int s : a->seasons) {
                std::string label = "Temporada " + std::to_string(s);
                gtk_combo_box_text_append(GTK_COMBO_BOX_TEXT(a->seasonCombo),
                                          std::to_string(s).c_str(), label.c_str());
            }
            if (!a->seasons.empty()) {
                gtk_combo_box_set_active(GTK_COMBO_BOX(a->seasonCombo), 0);
            }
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
        // nothing else to update
    }

    if (progress >= 1.0) gtk_progress_bar_set_fraction(GTK_PROGRESS_BAR(a->progress), 1.0);
    if (!message.empty()) {
        gtk_label_set_text(GTK_LABEL(a->statusLabel), message.c_str());
    } else if (kind == TaskKind::Series && ok) {
        gtk_label_set_text(GTK_LABEL(a->statusLabel), "Série carregada. Escolha um episódio para baixar.");
    } else if (ok) {
        gtk_label_set_text(GTK_LABEL(a->statusLabel), "Pronto");
    }
    return G_SOURCE_CONTINUE;
}

}  // namespace

int main(int argc, char** argv) {
    curl_global_init(CURL_GLOBAL_DEFAULT);
    gtk_init(&argc, &argv);

    App app;

    app.window = gtk_window_new(GTK_WINDOW_TOPLEVEL);
    gtk_window_set_title(GTK_WINDOW(app.window), "Saimo TV Downloader");
    gtk_window_set_default_size(GTK_WINDOW(app.window), 920, 700);
    g_signal_connect(app.window, "destroy", G_CALLBACK(gtk_main_quit), nullptr);
    gtk_container_set_border_width(GTK_CONTAINER(app.window), 8);

    GtkWidget* vbox = gtk_box_new(GTK_ORIENTATION_VERTICAL, 6);
    gtk_container_add(GTK_CONTAINER(app.window), vbox);

    // Top search bar
    GtkWidget* top = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(vbox), top, FALSE, FALSE, 0);
    app.searchEntry = gtk_search_entry_new();
    gtk_entry_set_placeholder_text(GTK_ENTRY(app.searchEntry), "Pesquisar filme ou série...");
    gtk_widget_set_hexpand(app.searchEntry, TRUE);
    gtk_box_pack_start(GTK_BOX(top), app.searchEntry, TRUE, TRUE, 0);
    g_signal_connect_swapped(app.searchEntry, "activate", G_CALLBACK(onSearchClicked), &app);
    app.searchBtn = gtk_button_new_with_label("Pesquisar");
    g_signal_connect_swapped(app.searchBtn, "clicked", G_CALLBACK(onSearchClicked), &app);
    gtk_box_pack_start(GTK_BOX(top), app.searchBtn, FALSE, FALSE, 0);

    // List controls
    GtkWidget* bar = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 6);
    gtk_box_pack_start(GTK_BOX(vbox), bar, FALSE, FALSE, 0);
    app.typeCombo = gtk_combo_box_text_new();
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.typeCombo), "Filmes");
    gtk_combo_box_text_append_text(GTK_COMBO_BOX_TEXT(app.typeCombo), "Séries");
    gtk_combo_box_set_active(GTK_COMBO_BOX(app.typeCombo), 0);
    gtk_box_pack_start(GTK_BOX(bar), app.typeCombo, FALSE, FALSE, 0);
    app.listBtn = gtk_button_new_with_label("Listar");
    g_signal_connect_swapped(app.listBtn, "clicked", G_CALLBACK(onListClicked), &app);
    gtk_box_pack_start(GTK_BOX(bar), app.listBtn, FALSE, FALSE, 0);
    app.prevBtn = gtk_button_new_with_label("‹ Anterior");
    g_signal_connect_swapped(app.prevBtn, "clicked", G_CALLBACK(onPrevClicked), &app);
    gtk_box_pack_start(GTK_BOX(bar), app.prevBtn, FALSE, FALSE, 0);
    app.pageLabel = gtk_label_new("Filmes");
    gtk_box_pack_start(GTK_BOX(bar), app.pageLabel, FALSE, FALSE, 6);
    app.nextBtn = gtk_button_new_with_label("Próxima ›");
    g_signal_connect_swapped(app.nextBtn, "clicked", G_CALLBACK(onNextClicked), &app);
    gtk_box_pack_start(GTK_BOX(bar), app.nextBtn, FALSE, FALSE, 0);

    app.downloadBtn = gtk_button_new_with_label("Baixar selecionado");
    g_signal_connect_swapped(app.downloadBtn, "clicked", G_CALLBACK(onDownloadClicked), &app);
    gtk_box_pack_end(GTK_BOX(bar), app.downloadBtn, FALSE, FALSE, 0);
    app.viewBtn = gtk_button_new_with_label("Ver: Pôster");
    g_signal_connect(app.viewBtn, "clicked", G_CALLBACK(onViewToggle), &app);
    gtk_box_pack_end(GTK_BOX(bar), app.viewBtn, FALSE, FALSE, 0);

    // Main stack: catalog / series detail
    app.mainStack = gtk_stack_new();
    gtk_box_pack_start(GTK_BOX(vbox), app.mainStack, TRUE, TRUE, 0);

    // Catalog page
    app.viewStack = gtk_stack_new();
    gtk_stack_add_named(GTK_STACK(app.mainStack), app.viewStack, "catalog");

    // List view
    app.listStore = gtk_list_store_new(4, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING, G_TYPE_STRING);
    app.listView = gtk_tree_view_new_with_model(GTK_TREE_MODEL(app.listStore));
    g_object_unref(app.listStore);
    gtk_tree_view_set_headers_visible(GTK_TREE_VIEW(app.listView), TRUE);
    {
        const char* titles[] = {"Título", "Info", "Tipo"};
        for (int i = 0; i < 3; ++i) {
            GtkCellRenderer* r = gtk_cell_renderer_text_new();
            g_object_set(r, "ellipsize", PANGO_ELLIPSIZE_END, nullptr);
            GtkTreeViewColumn* col = gtk_tree_view_column_new_with_attributes(
                titles[i], r, "text", i, nullptr);
            gtk_tree_view_column_set_resizable(col, TRUE);
            if (i == 0) {
                gtk_tree_view_column_set_expand(col, TRUE);
            } else {
                gtk_tree_view_column_set_sizing(col, GTK_TREE_VIEW_COLUMN_FIXED);
                gtk_tree_view_column_set_fixed_width(col, i == 1 ? 130 : 70);
            }
            gtk_tree_view_append_column(GTK_TREE_VIEW(app.listView), col);
        }
    }
    g_signal_connect(gtk_tree_view_get_selection(GTK_TREE_VIEW(app.listView)), "changed",
                     G_CALLBACK(onListSelectionChanged), &app);
    g_signal_connect(app.listView, "row-activated", G_CALLBACK(onListRowActivated), &app);
    GtkWidget* scroll1 = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll1), GTK_POLICY_AUTOMATIC,
                                   GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll1), app.listView);
    gtk_stack_add_named(GTK_STACK(app.viewStack), scroll1, "list");

    // Poster grid view
    app.flowBox = gtk_flow_box_new();
    gtk_flow_box_set_selection_mode(GTK_FLOW_BOX(app.flowBox), GTK_SELECTION_SINGLE);
    gtk_flow_box_set_activate_on_single_click(GTK_FLOW_BOX(app.flowBox), TRUE);
    gtk_flow_box_set_homogeneous(GTK_FLOW_BOX(app.flowBox), TRUE);
    gtk_flow_box_set_min_children_per_line(GTK_FLOW_BOX(app.flowBox), 2);
    gtk_flow_box_set_max_children_per_line(GTK_FLOW_BOX(app.flowBox), 8);
    gtk_flow_box_set_row_spacing(GTK_FLOW_BOX(app.flowBox), 12);
    gtk_flow_box_set_column_spacing(GTK_FLOW_BOX(app.flowBox), 10);
    gtk_container_set_border_width(GTK_CONTAINER(app.flowBox), 8);
    g_signal_connect(app.flowBox, "selected-children-changed", G_CALLBACK(onFlowSelectionChanged), &app);
    g_signal_connect(app.flowBox, "child-activated", G_CALLBACK(onFlowChildActivated), &app);
    GtkWidget* scroll2 = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(scroll2), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(scroll2), app.flowBox);
    gtk_stack_add_named(GTK_STACK(app.viewStack), scroll2, "posters");
    gtk_stack_set_visible_child_name(GTK_STACK(app.viewStack), "list");

    // Series page
    GtkWidget* seriesPage = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    GtkWidget* seriesHead = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 10);
    gtk_box_pack_start(GTK_BOX(seriesPage), seriesHead, FALSE, FALSE, 0);
    GtkWidget* backBtn = gtk_button_new_with_label("‹ Voltar");
    g_signal_connect_swapped(backBtn, "clicked", G_CALLBACK(onBackClicked), &app);
    gtk_box_pack_start(GTK_BOX(seriesHead), backBtn, FALSE, FALSE, 0);
    app.seriesTitleLabel = gtk_label_new("");
    gtk_label_set_ellipsize(GTK_LABEL(app.seriesTitleLabel), PANGO_ELLIPSIZE_END);
    gtk_label_set_xalign(GTK_LABEL(app.seriesTitleLabel), 0.0f);
    gtk_box_pack_start(GTK_BOX(seriesHead), app.seriesTitleLabel, TRUE, TRUE, 0);

    GtkWidget* seriesContent = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 14);
    gtk_box_pack_start(GTK_BOX(seriesPage), seriesContent, TRUE, TRUE, 0);
    app.seriesPoster = gtk_image_new();
    gtk_widget_set_size_request(app.seriesPoster, kPosterW, kPosterH);
    gtk_widget_set_valign(app.seriesPoster, GTK_ALIGN_START);
    setImagePlaceholder(app.seriesPoster);
    gtk_box_pack_start(GTK_BOX(seriesContent), app.seriesPoster, FALSE, FALSE, 0);

    GtkWidget* seriesRight = gtk_box_new(GTK_ORIENTATION_VERTICAL, 8);
    gtk_box_pack_start(GTK_BOX(seriesContent), seriesRight, TRUE, TRUE, 0);
    app.seriesMetaLabel = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app.seriesMetaLabel), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(app.seriesMetaLabel), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(app.seriesMetaLabel), "dim-label");
    gtk_box_pack_start(GTK_BOX(seriesRight), app.seriesMetaLabel, FALSE, FALSE, 0);

    GtkWidget* seasonRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(seriesRight), seasonRow, FALSE, FALSE, 0);
    GtkWidget* seasonLabel = gtk_label_new("Temporada:");
    gtk_box_pack_start(GTK_BOX(seasonRow), seasonLabel, FALSE, FALSE, 0);
    app.seasonCombo = gtk_combo_box_text_new();
    g_signal_connect(app.seasonCombo, "changed", G_CALLBACK(onSeasonChanged), &app);
    gtk_box_pack_start(GTK_BOX(seasonRow), app.seasonCombo, FALSE, FALSE, 0);

    app.episodesList = gtk_list_box_new();
    gtk_list_box_set_selection_mode(GTK_LIST_BOX(app.episodesList), GTK_SELECTION_NONE);
    app.episodesScroll = gtk_scrolled_window_new(nullptr, nullptr);
    gtk_scrolled_window_set_policy(GTK_SCROLLED_WINDOW(app.episodesScroll), GTK_POLICY_NEVER,
                                   GTK_POLICY_AUTOMATIC);
    gtk_container_add(GTK_CONTAINER(app.episodesScroll), app.episodesList);
    gtk_box_pack_start(GTK_BOX(seriesRight), app.episodesScroll, TRUE, TRUE, 0);
    gtk_stack_add_named(GTK_STACK(app.mainStack), seriesPage, "series");
    gtk_stack_set_visible_child_name(GTK_STACK(app.mainStack), "catalog");

    // Bottom status + download info
    GtkWidget* bottom = gtk_box_new(GTK_ORIENTATION_VERTICAL, 4);
    gtk_box_pack_start(GTK_BOX(vbox), bottom, FALSE, FALSE, 0);
    GtkWidget* statusRow = gtk_box_new(GTK_ORIENTATION_HORIZONTAL, 8);
    gtk_box_pack_start(GTK_BOX(bottom), statusRow, FALSE, FALSE, 0);
    app.statusLabel = gtk_label_new("Pesquise ou liste títulos para começar.");
    gtk_label_set_xalign(GTK_LABEL(app.statusLabel), 0.0f);
    gtk_label_set_ellipsize(GTK_LABEL(app.statusLabel), PANGO_ELLIPSIZE_END);
    gtk_box_pack_start(GTK_BOX(statusRow), app.statusLabel, TRUE, TRUE, 0);
    app.progress = gtk_progress_bar_new();
    gtk_widget_set_size_request(app.progress, 220, -1);
    gtk_box_pack_end(GTK_BOX(statusRow), app.progress, FALSE, FALSE, 0);
    app.infoLabel = gtk_label_new("");
    gtk_label_set_xalign(GTK_LABEL(app.infoLabel), 0.0f);
    gtk_label_set_line_wrap(GTK_LABEL(app.infoLabel), TRUE);
    gtk_label_set_selectable(GTK_LABEL(app.infoLabel), TRUE);
    gtk_style_context_add_class(gtk_widget_get_style_context(app.infoLabel), "dim-label");
    gtk_box_pack_start(GTK_BOX(bottom), app.infoLabel, FALSE, FALSE, 0);
    gtk_widget_set_no_show_all(app.infoLabel, TRUE);
    gtk_widget_show(app.infoLabel);

    g_timeout_add(120, onTimer, &app);

    gtk_widget_show_all(app.window);
    onListClicked(&app);
    gtk_main();
    curl_global_cleanup();
    return 0;
}
