#include "macky/reports.hpp"

#include "macky/diag_export.hpp"
#include "macky/game_launch.hpp"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iterator>
#include <regex>

namespace fs = std::filesystem;

namespace macky::reports {
namespace {

fs::path Folder(const std::string& state_dir) { return fs::path(state_dir) / "reports"; }
fs::path Config(const std::string& state_dir) { return Folder(state_dir) / "reports.cfg"; }

std::string ReadText(const fs::path& p, size_t tail = 0) {
    std::ifstream in(p, std::ios::binary);
    if (!in) return "";
    if (tail) {
        in.seekg(0, std::ios::end);
        const auto size = static_cast<size_t>(in.tellg());
        in.seekg(static_cast<std::streamoff>(size > tail ? size - tail : 0));
        // The first line may be cut, and half a line cannot be cleaned: it goes away.
        if (size > tail) { std::string half; std::getline(in, half); }
    }
    return std::string((std::istreambuf_iterator<char>(in)), {});
}

std::string Id(const std::string& state_dir) {
    static const std::regex line("(^|\n)id=([0-9a-f]{32})\n");
    std::smatch m;
    const std::string text = ReadText(Config(state_dir));
    return std::regex_search(text, m, line) ? m[2].str() : "";
}

// What the Worker takes for a field: anything else is left out here, so a report is never refused for a space.
std::string Only(const std::string& text, const char* allowed, size_t max) {
    std::string out;
    for (unsigned char c : text)
        if (c < 0x80 && (std::isalnum(c) || std::string_view(allowed).find(static_cast<char>(c)) != std::string_view::npos)) out += static_cast<char>(c);
    return out.substr(0, max);
}
std::string OrUnknown(std::string text) { return text.empty() ? "unknown" : text; }

std::vector<fs::path> Waiting(const std::string& state_dir) {
    std::vector<fs::path> files;
    std::error_code ec;
    for (const auto& e : fs::directory_iterator(Folder(state_dir) / "queue", ec))
        if (e.path().extension() == ".json") files.push_back(e.path());
    std::sort(files.begin(), files.end());  // the name is the time
    return files;
}
void Remove(fs::path file) {
    std::error_code ec;
    fs::remove(file, ec);
    fs::remove(file.replace_extension(".txt"), ec);
}

} // namespace

bool Enabled(const std::string& state_dir) {
    const std::string text = "\n" + ReadText(Config(state_dir));
    return text.find("\nsend=yes\n") != std::string::npos && !Id(state_dir).empty();
}

bool SetEnabled(const std::string& state_dir, bool on) {
    if (on && Enabled(state_dir)) return true;
    std::error_code ec;
    fs::create_directories(Folder(state_dir), ec);
    std::string text = "# Send failure reports, chosen in the launcher's Settings (MackyGames).\nsend=no\n";
    if (on) {
        unsigned char random[16];
        arc4random_buf(random, sizeof random);
        char id[33];
        for (int i = 0; i < 16; ++i) std::snprintf(id + 2 * i, 3, "%02x", random[i]);
        text = "# Send failure reports, chosen in the launcher's Settings (MackyGames).\nsend=yes\nid=" + std::string(id) + "\n";
    }
    const bool ok = game::WriteFileAtomic(Config(state_dir).string(), text);
    if (!on) for (const auto& f : Waiting(state_dir)) Remove(f);
    return ok;
}

std::string LastSent(const std::string& state_dir) {
    std::error_code ec;
    const fs::path file = Folder(state_dir) / "last-sent.txt";
    return fs::exists(file, ec) ? file.string() : "";
}

std::string GuestAddress(const std::string& log) {
    // The last one: a game may survive the first (it probes memory), never the last.
    static const std::regex lines("\\[x64\\] access violation in thread 0x[0-9a-f]+ at 0x([0-9a-f]{1,16})|UnhandledExceptionFilter: code=0x[0-9A-F]+ eip=0x([0-9a-f]{1,8})");
    std::string at;
    for (std::sregex_iterator i(log.begin(), log.end(), lines), end; i != end; ++i) at = (*i)[1].matched ? (*i)[1].str() : (*i)[2].str();
    return at;
}

std::string Build(const Options& o, const Failure& f, const std::string& id, std::string* readable) {
    const std::string raw = (f.log.empty() ? "" : ReadText(f.log, 1 << 20)) + (f.detail.empty() ? "" : "\n" + f.detail + "\n");
    const char* user = std::getenv("USER");
    std::string log = diag::SanitizeLog(raw, o.home_dir.empty() ? game::HomeDir() : o.home_dir, o.user_name.empty() ? (user ? user : "") : o.user_name,
                                        kMaxLogLines, o.names.empty() ? diag::PrivateNames() : o.names);
    const diag::MacInfo mac = diag::ThisMac();
    const std::vector<std::pair<std::string, std::string>> fields = {
        {"game_id", o.game_id},
        {"exe_sha256", o.exe_path.empty() ? "" : diag::Sha256File(o.exe_path)},
        {"app_version", OrUnknown(Only(o.app_version.empty() ? diag::BundleVersion() : o.app_version, "._+-", 32))},
        {"core_version", OrUnknown(Only(diag::CoreVersion(), "._+-", 40))},
        {"report_id", id},
        {"mac_model", OrUnknown(Only(mac.model, ",", 32))},
        {"chip", OrUnknown(Only(mac.chip, " ", 40))},
        {"macos", OrUnknown(Only(mac.macos, ".", 16))},
        {"kind", f.kind},
        {"where", OrUnknown(Only(f.where, "_-", 40))},
        {"code", OrUnknown(Only(f.code, "_-", 40))},
        {"at", f.kind == "crash" ? GuestAddress(raw) : ""},
    };
    std::string head = "{\"v\":" + std::to_string(kFormatVersion) + ",\"memory_gb\":" + std::to_string(mac.memory_gb), text;
    for (const auto& [key, value] : fields) {
        head += "," + steps::Quote(key) + ":" + steps::Quote(value);
        text += key + ": " + value + "\n";
    }
    text += "memory_gb: " + std::to_string(mac.memory_gb) + "\n";
    // Too long: the oldest lines go first.
    std::string body;
    while ((body = head + ",\"log\":" + steps::Quote(log) + "}").size() > kMaxBodyBytes) {
        const size_t cut = log.find('\n', log.size() / 8);
        log = cut == std::string::npos ? "" : log.substr(cut + 1);
    }
    if (readable) *readable = text + "\n" + log;
    return body;
}

bool Queue(const Options& o, const Failure& f) {
    if (o.endpoint_url.empty() || !Enabled(o.state_dir) || (f.kind != "crash" && f.kind != "step")) return false;
    std::string text;
    const std::string body = Build(o, f, Id(o.state_dir), &text);
    std::error_code ec;
    const fs::path folder = Folder(o.state_dir) / "queue";
    fs::create_directories(folder, ec);
    char name[32];
    std::snprintf(name, sizeof name, "%020lld", static_cast<long long>(std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::system_clock::now().time_since_epoch()).count()));
    // The text first: a report is there when its .json is.
    if (!game::WriteFileAtomic((folder / (std::string(name) + ".txt")).string(), text)) return false;
    if (!game::WriteFileAtomic((folder / (std::string(name) + ".json")).string(), body)) return false;
    auto files = Waiting(o.state_dir);
    for (size_t i = 0; i + kMaxQueued < files.size(); ++i) Remove(files[i]);
    return true;
}

Sent Flush(const Options& o, const shared_cache::Sender& sender, std::chrono::seconds budget) {
    Sent r;
    if (o.endpoint_url.empty()) return r;
    const auto end = std::chrono::steady_clock::now() + budget;
    for (const auto& file : Waiting(o.state_dir)) {
        if (!Enabled(o.state_dir)) break;  // the player may say no while this works
        std::error_code ec;
        const auto age = std::chrono::system_clock::now().time_since_epoch() - std::chrono::microseconds(std::atoll(file.stem().c_str()));
        const double left = std::chrono::duration<double>(end - std::chrono::steady_clock::now()).count();
        if (age > std::chrono::hours(24 * kKeepDays)) { Remove(file); continue; }
        if (left < 0.2) break;
        const auto result = sender(ReadText(file), std::min(left, 10.0));
        if (result == shared_cache::SendResult::Retry) break;
        if (result == shared_cache::SendResult::Sent) {
            ++r.sent;
            fs::rename(fs::path(file).replace_extension(".txt"), Folder(o.state_dir) / "last-sent.txt", ec);
        } else ++r.refused;
        Remove(file);
    }
    r.waiting = static_cast<unsigned>(Waiting(o.state_dir).size());
    return r;
}

int Command(steps::Writer& out, const Options& o, const std::vector<std::string>& a, const shared_cache::Sender& sender) {
    if (a.empty()) return 1;
    if (a[0] == "failure" && a.size() >= 4) {
        Failure f{a[1], a[2], a[3], a.size() > 4 ? a[4] : "", a.size() > 5 ? a[5] : ""};
        if (f.kind == "step" && f.log.empty()) f.log = o.state_dir + "/prepare/" + Only(f.where, "_-", 40) + ".log";
        Queue(o, f);
    }
    Sent r;
    if (Enabled(o.state_dir) && !Waiting(o.state_dir).empty()) r = Flush(o, sender ? sender : shared_cache::HttpSender(o.endpoint_url, "/v1/report"));
    out.Line(steps::Object().Text("result", "reports").Number("sent", r.sent).Number("refused", r.refused).Number("waiting", r.waiting)
                 .Text("last_report", LastSent(o.state_dir)));
    return 0;
}

} // namespace macky::reports
