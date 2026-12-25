#include <algorithm>
#include <cctype>
#include <chrono>
#include <cstdio>
#include <ctime>
#include <filesystem>
#include <map>
#include <memory>
#ifndef _WIN32
#include <cerrno>
#include <sys/stat.h>
#include <unistd.h>
#else
#include <io.h>
#endif

#include "kernel/disc.h"
#include "kernel/kernel.h"
#include "kernel/exports.h"

namespace fs = std::filesystem;

namespace kernel {

namespace {

std::mutex g_links_lock;
std::map<std::string, std::string> g_links;    // upper case "\??\D:" -> "\Device\CdRom0"
std::map<std::string, fs::path> g_devices;     // upper case device -> host directory
constexpr char kCdRom[] = "\\DEVICE\\CDROM0";

std::string Upper(std::string s) {
    for (char& c : s) c = char(std::toupper(uint8_t(c)));
    return s;
}

std::string Normalize(std::string p) {
    std::replace(p.begin(), p.end(), '/', '\\');
    std::string out;
    for (char c : p) {
        if (c == '\\' && !out.empty() && out.back() == '\\') continue;
        out += c;
    }
    while (out.size() > 1 && out.back() == '\\') out.pop_back();
    return out;
}

bool HostExists(const fs::path& p);

// host lookup that ignores case on file systems that do not
fs::path MatchCase(const fs::path& dir, const std::vector<std::string>& parts) {
    fs::path cur = dir;
    for (auto& part : parts) {
        if (part.empty() || part == ".") continue;
        if (part == "..") {
            cur = cur.parent_path();
            continue;
        }
        fs::path direct = cur / part;
        std::error_code ec;
        if (HostExists(direct)) {
            cur = direct;
            continue;
        }
        bool found = false;
        std::string want = Upper(part);
        for (auto& e : fs::directory_iterator(cur, ec)) {
            if (Upper(e.path().filename().string()) == want) {
                cur = e.path();
                found = true;
                break;
            }
        }
        if (!found) cur = direct;
    }
    return cur;
}

// A file on the host, open once however many handles the title has to it. The Switch's card will not open a file a
// second time while a handle to it can write, not even for stat or truncate by name; Fable asks for the size and the
// attributes of the files it is unpacking, and took the refusal for a damaged disc.
struct HostFile {
    std::string key;  // in g_open
    fs::path path;
    FILE* fp = nullptr;
    bool writable = false;
    int handles = 0;
    bool remove = false;  // when the last handle closes
    uint64_t time = 0;  // as it was when opened
    std::mutex io;      // seek and transfer stay together. Taken after g_open_lock, never before it
};
std::mutex g_open_lock;
std::map<std::string, std::unique_ptr<HostFile>> g_open;

std::string OpenKey(const fs::path& p) {
    std::string k = Upper(p.string());
    std::replace(k.begin(), k.end(), '\\', '/');
    return k;
}

// with g_open_lock held
HostFile* FindOpen(const fs::path& p) {
    auto it = g_open.find(OpenKey(p));
    return it == g_open.end() ? nullptr : it->second.get();
}

// one handle less; the last one closes the file, and removes it when any of them asked for that
void CloseShared(HostFile* h, bool remove) {
    std::lock_guard<std::mutex> open(g_open_lock);
    h->remove |= remove;
    if (--h->handles) return;
    if (h->fp) std::fclose(h->fp);
    const bool gone = h->remove;
    const fs::path path = h->path;
    g_open.erase(std::string(h->key));
    std::error_code ec;
    if (gone) fs::remove(path, ec);
}

struct File : Object {
    fs::path host;
    std::string xbox;
    HostFile* hf = nullptr;  // from OpenShared
    const Disc::Entry* entry = nullptr;  // on the disc image instead of a host path
    std::shared_ptr<const std::vector<uint8_t>> mem;  // changed by a FilePatch: read from here, never written
    bool dir = false;
    uint64_t pos = 0;
    std::vector<fs::directory_entry> entries;
    std::vector<const Disc::Entry*> disc_entries;
    size_t next = 0;
    bool listed = false;
    bool delete_on_close = false;
    // opened without FILE_SYNCHRONOUS_IO_(NON)ALERT (0x10, 0x20): a transfer returns STATUS_PENDING after
    // completing, as the console's asynchronous I/O does, so ReadFile with an OVERLAPPED reports ERROR_IO_PENDING.
    // A title's music streamer may take an immediate success for the end of the stream.
    bool async = false;
    std::mutex io;  // for a file on the disc image; on the host HostFile::io
    File() : Object(ObjType::File) {}
    ~File() override {
        if (hf) {
            CloseShared(hf, delete_on_close);
        } else if (delete_on_close) {
            std::error_code ec;
            fs::remove(host, ec);
        }
    }
};

struct Link : Object {
    std::string target;
    Link() : Object(ObjType::SymLink) {}
};

uint64_t ToFileTime(fs::file_time_type t) {
    using namespace std::chrono;
    auto sys = time_point_cast<nanoseconds>(t - fs::file_time_type::clock::now() + system_clock::now());
    return uint64_t(sys.time_since_epoch().count() / 100 + 116444736000000000ll);
}

uint64_t HostTime(const fs::path& p) {
    {
        std::lock_guard<std::mutex> open(g_open_lock);
        if (HostFile* h = FindOpen(p)) return h->time;
    }
#ifdef __SWITCH__
    struct stat st;
    if (::stat(p.c_str(), &st)) return 116444736000000000ull;
    return uint64_t(st.st_mtime) * 10000000ull + 116444736000000000ull;
#else
    std::error_code ec;
    return ToFileTime(fs::last_write_time(p, ec));
#endif
}

// the size of an open file, through its own handle
uint64_t OpenSize(HostFile& h) {
    std::lock_guard<std::mutex> io(h.io);
    if (!h.fp) return 0;
    std::fflush(h.fp);
#ifdef _WIN32
    _fseeki64(h.fp, 0, SEEK_END);
    return uint64_t(_ftelli64(h.fp));
#else
    fseeko(h.fp, 0, SEEK_END);
    return uint64_t(ftello(h.fp));
#endif
}

uint64_t HostSize(const fs::path& p, std::error_code& ec) {
    {
        std::lock_guard<std::mutex> open(g_open_lock);
        if (HostFile* h = FindOpen(p)) return OpenSize(*h);
    }
#ifdef __SWITCH__
    struct stat st;
    if (::stat(p.c_str(), &st)) {
        ec = std::error_code(errno, std::generic_category());
        return uint64_t(-1);
    }
    ec.clear();
    return uint64_t(st.st_size);
#else
    return fs::file_size(p, ec);
#endif
}

bool HostExists(const fs::path& p) {
    {
        std::lock_guard<std::mutex> open(g_open_lock);
        if (FindOpen(p)) return true;
    }
    std::error_code ec;
    return fs::exists(p, ec);
}

bool HostIsDir(const fs::path& p) {
    {
        std::lock_guard<std::mutex> open(g_open_lock);
        if (FindOpen(p)) return false;
    }
    std::error_code ec;
    return fs::is_directory(p, ec);
}

// cuts or extends an open file, through its own handle
bool ResizeOpen(HostFile& h, uint64_t size) {
    std::lock_guard<std::mutex> io(h.io);
    if (!h.fp || !h.writable) return false;
    std::fflush(h.fp);
#ifdef _WIN32
    return _chsize_s(_fileno(h.fp), int64_t(size)) == 0;
#else
    return ::ftruncate(fileno(h.fp), off_t(size)) == 0;
#endif
}

// the file for one more handle: the one already open, or opened now; empty makes it (again) with no bytes. Null when
// the host refuses. A file that only opens for reading comes back so (writable)
HostFile* OpenShared(const fs::path& p, bool write, bool empty) {
    std::lock_guard<std::mutex> open(g_open_lock);
    if (HostFile* h = FindOpen(p)) {
        if (write && !h->writable) {
            std::lock_guard<std::mutex> io(h->io);
            if (h->fp) std::fclose(h->fp);
            h->fp = std::fopen(p.string().c_str(), "r+b");
            h->writable = h->fp != nullptr;
            if (!h->fp) h->fp = std::fopen(p.string().c_str(), "rb");
            if (!h->fp) LOGE("files: %s lost while opening it for writing", p.string().c_str());
        }
        if (!h->fp || (empty && (!h->writable || !ResizeOpen(*h, 0)))) return nullptr;
        h->handles++;
        return h;
    }
    auto h = std::make_unique<HostFile>();
    h->key = OpenKey(p);
    h->path = p;
#ifdef __SWITCH__
    struct stat st;
    // a file made now has no time on the card yet
    h->time = 116444736000000000ull + uint64_t(empty || ::stat(p.c_str(), &st) ? std::time(nullptr) : st.st_mtime) * 10000000ull;
#else
    std::error_code ec;
    h->time = ToFileTime(empty ? fs::file_time_type::clock::now() : fs::last_write_time(p, ec));
#endif
    h->writable = write || empty;
    h->fp = std::fopen(p.string().c_str(), empty ? "w+b" : write ? "r+b" : "rb");
    if (!h->fp && write && !empty) {  // read only media
        h->writable = false;
        h->fp = std::fopen(p.string().c_str(), "rb");
    }
    if (!h->fp) return nullptr;
    h->handles = 1;
    HostFile* got = h.get();
    g_open[got->key] = std::move(h);
    return got;
}

void FillNetworkInfo(uint32_t out, uint64_t t, uint64_t size, bool dir) {
    for (int i = 0; i < 4; i++) W64(out + i * 8, t);
    W64(out + 0x20, (size + 0xFFF) & ~0xFFFull);
    W64(out + 0x28, size);
    W32(out + 0x30, dir ? 0x10 : 0x80);  // FILE_ATTRIBUTE_DIRECTORY or NORMAL
}

void FillNetworkInfo(uint32_t out, const fs::path& p) {
    std::error_code ec;
    bool dir = HostIsDir(p);
    FillNetworkInfo(out, HostTime(p), dir ? 0 : HostSize(p, ec), dir);
}

void FillNetworkInfo(uint32_t out, const Disc::Entry& e) {
    FillNetworkInfo(out, MountedDisc()->Time(), e.dir ? 0 : e.size, e.dir);
}

bool WildMatch(const std::string& pat, const std::string& s) {
    size_t p = 0, i = 0, star = std::string::npos, mark = 0;
    while (i < s.size()) {
        if (p < pat.size() && (pat[p] == '?' || std::toupper(uint8_t(pat[p])) == std::toupper(uint8_t(s[i])))) {
            p++;
            i++;
        } else if (p < pat.size() && pat[p] == '*') {
            star = p++;
            mark = i;
        } else if (star != std::string::npos) {
            p = star + 1;
            i = ++mark;
        } else {
            return false;
        }
    }
    while (p < pat.size() && pat[p] == '*') p++;
    return p == pat.size();
}

// past 2 GB a long offset wraps on Windows
void Seek(FILE* fp, uint64_t pos) {
#ifdef _WIN32
    _fseeki64(fp, int64_t(pos), SEEK_SET);
#else
    fseeko(fp, off_t(pos), SEEK_SET);
#endif
}

void IoStatus(uint32_t iosb, uint32_t status, uint32_t info) {
    if (!iosb) return;
    W32(iosb, status);
    W32(iosb + 4, info);
}

std::shared_ptr<File> FileFromHandle(uint32_t h) {
    ObjectRef o = FromHandle(h);
    if (!o || o->type != ObjType::File) return nullptr;
    return std::static_pointer_cast<File>(o);
}

std::string ObjectName(uint32_t attrs, uint32_t* root = nullptr) {
    if (root) *root = R32(attrs);
    return ReadAnsiString(R32(attrs + 4));
}

void Complete(uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb) {
    if (event)
        if (ObjectRef e = FromHandle(event)) SetEvent(*e);
    if (apc && Current()) QueueApc(*Current(), apc, apc_ctx, iosb, 0);
}

}  // namespace

std::string ReadAnsiString(uint32_t str) {
    if (!str) return {};
    uint16_t len = R16(str);
    uint32_t buf = R32(str + 4);
    if (!buf) return {};
    return std::string(reinterpret_cast<const char*>(HostPtr(buf)), len);
}

std::string ReadCString(uint32_t va, size_t max) {
    std::string s;
    if (!va) return s;
    for (size_t i = 0; i < max; i++) {
        char c = char(G<uint8_t>(va + uint32_t(i)));
        if (!c) break;
        s += c;
    }
    return s;
}

void MountDefaults(const std::string& game_dir, const std::string& data_dir) {
    std::lock_guard<std::mutex> lock(g_links_lock);
    fs::path d = data_dir;
    g_devices[kCdRom] = game_dir;
    g_devices["\\DEVICE\\HARDDISK0\\PARTITION1"] = d / "E";
    g_devices["\\DEVICE\\HARDDISK0\\PARTITION2"] = d / "C";
    g_devices["\\DEVICE\\HARDDISK0\\PARTITION3"] = d / "X";
    g_devices["\\DEVICE\\HARDDISK0\\PARTITION4"] = d / "Y";
    g_devices["\\DEVICE\\HARDDISK0\\PARTITION5"] = d / "Z";
    // FABLE: N: holds the page file (N:\PageFile.bin, xboot.ini DiskSize). The boot code that would map it is skipped
    // with demand paging, but the loader still asks N:\ for its sector size (0x1E8BA8) and divides by it (0x47026).
    g_devices["\\DEVICE\\FABLEPAGEFILE"] = d / "N";
    for (auto& [k, v] : g_devices) {
        std::error_code ec;
        fs::create_directories(v, ec);
    }
    // FABLE: the first start unpacks the disc's archives to Z:\data and writes this marker at its end. A start that was
    // broken off leaves files the title would take as they are and crash on: without the marker they are unpacked again
    // (Z:\Saves beside them stays).
    std::error_code ec;
    if (!fs::exists(d / "Z" / "correct_install_marker.dat", ec) && !ec && fs::exists(d / "Z" / "data", ec)) {
        fs::remove_all(d / "Z" / "data", ec);
        if (ec) LOGW("files: the unfinished cache on Z: cannot be removed (%s)", ec.message().c_str());
        else LOGR("files: unfinished cache on Z: removed, the title unpacks it again");
    }
    g_links["\\??\\D:"] = "\\Device\\CdRom0";
    g_links["\\??\\N:"] = "\\Device\\FablePageFile";
    const Disc* disc = MountedDisc();
    LOGI("files: D: is %s, hard disk under %s", disc ? disc->Path().string().c_str() : game_dir.c_str(), data_dir.c_str());
}

bool CreateSymbolicLink(const std::string& link, const std::string& target) {
    std::lock_guard<std::mutex> lock(g_links_lock);
    g_links[Upper(Normalize(link))] = Normalize(target);
    LOGI("files: link %s -> %s", link.c_str(), target.c_str());
    return true;
}

bool DeleteSymbolicLink(const std::string& link) {
    std::lock_guard<std::mutex> lock(g_links_lock);
    return g_links.erase(Upper(Normalize(link))) != 0;
}

std::string QuerySymbolicLink(const std::string& link) {
    std::lock_guard<std::mutex> lock(g_links_lock);
    auto it = g_links.find(Upper(Normalize(link)));
    return it == g_links.end() ? std::string() : it->second;
}

namespace {

struct Target {
    std::string host;                    // empty on the disc image or unmapped
    bool disc = false;                   // on the mounted disc image
    const Disc::Entry* entry = nullptr;  // there: the file or folder, null when missing
};

Target Resolve(const std::string& xbox_path, uint32_t root_handle) {
    std::string p = Normalize(xbox_path);
    if (root_handle) {
        if (auto f = FileFromHandle(root_handle)) p = Normalize(f->xbox + "\\" + p);
    }
    if (p.size() >= 2 && p[1] == ':') p = "\\??\\" + p;
    std::lock_guard<std::mutex> lock(g_links_lock);
    for (int depth = 0; depth < 8; depth++) {
        std::string up = Upper(p);
        bool changed = false;
        for (auto& [k, v] : g_links) {
            if (up.compare(0, k.size(), k) == 0 && (up.size() == k.size() || up[k.size()] == '\\')) {
                p = v + p.substr(k.size());
                changed = true;
                break;
            }
        }
        if (!changed) break;
    }
    std::string up = Upper(p);
    const std::pair<const std::string, fs::path>* best = nullptr;
    for (auto& e : g_devices)
        if (up.compare(0, e.first.size(), e.first) == 0 && (up.size() == e.first.size() || up[e.first.size()] == '\\'))
            if (!best || e.first.size() > best->first.size()) best = &e;
    if (!best) return {};
    std::vector<std::string> parts;
    std::string rest = p.substr(best->first.size());
    size_t s = 0;
    while (s < rest.size()) {
        size_t e = rest.find('\\', s);
        if (e == std::string::npos) e = rest.size();
        if (e > s) parts.push_back(rest.substr(s, e - s));
        s = e + 1;
    }
    // no Xbox name holds ':', and fs::path would take "D:" as a host drive
    for (auto& part : parts)
        if (part.find(':') != std::string::npos) return {};
    if (best->first == kCdRom)
        if (const Disc* disc = MountedDisc()) return {{}, true, disc->Find(parts)};
    return {MatchCase(best->second, parts).string()};
}

// the changed bytes of a file with a FilePatch, null for every other; made once
std::vector<std::pair<std::string, FilePatch>>& Patches() {
    static std::vector<std::pair<std::string, FilePatch>> list;
    return list;
}

std::shared_ptr<const std::vector<uint8_t>> Patched(const std::string& name) {
    std::string up = Upper(Normalize(name));
    for (auto& [end, patch] : Patches()) {
        if (up.size() < end.size() || up.compare(up.size() - end.size(), end.size(), end)) continue;
        static std::mutex lock;
        static std::map<std::string, std::shared_ptr<const std::vector<uint8_t>>> made;
        std::lock_guard<std::mutex> hold(lock);
        auto it = made.find(end);
        if (it != made.end()) return it->second;
        auto data = std::make_shared<std::vector<uint8_t>>();
        if (!ReadGameFile(name, *data)) return nullptr;
        if (!patch(name, *data)) data = nullptr;
        return made[end] = data;
    }
    return nullptr;
}

// the disc image is read only: nothing on it is created, replaced or written
uint32_t OpenOnDisc(const Disc::Entry* e, const std::string& name, uint32_t handle_out, uint32_t iosb, uint32_t disposition,
                    uint32_t options) {
    if (!e && (disposition == 1 || disposition == 4)) {  // FILE_OPEN or FILE_OVERWRITE need an existing file
        { static int n = 0; if (n++ < 40) LOGR("files: missing %s (disc)", name.c_str()); }  // FABLE diagnostic
        IoStatus(iosb, kObjectNameNotFound, 5);
        return kObjectNameNotFound;
    }
    if (!e || (disposition != 1 && disposition != 3)) {
        IoStatus(iosb, kAccessDenied, 0);
        return kAccessDenied;
    }
    if (e->dir && !(options & 1) && (options & 0x40)) {  // options 1 FILE_DIRECTORY_FILE, 0x40 FILE_NON_DIRECTORY_FILE
        IoStatus(iosb, kFileIsADirectory, 0);
        return kFileIsADirectory;
    }
    auto f = std::make_shared<File>();
    f->xbox = Normalize(name);
    f->entry = e;
    f->async = !(options & 0x30);
    f->dir = e->dir;
    if (!e->dir) f->mem = Patched(name);
    W32(handle_out, NewHandle(f));
    IoStatus(iosb, kSuccess, 1);
    LOG_FIRST(400, "open %s", name.c_str());
    return kSuccess;
}

}  // namespace

std::string ResolvePath(const std::string& xbox_path, uint32_t root_handle) { return Resolve(xbox_path, root_handle).host; }

void PatchFile(const char* end, FilePatch patch) { Patches().emplace_back(end, patch); }

bool ReadGameFile(const std::string& xbox_path, std::vector<uint8_t>& out) {
    Target t = Resolve(xbox_path, 0);
    if (t.disc) {
        if (!t.entry || t.entry->dir) return false;
        out.resize(t.entry->size);
        return MountedDisc()->Read(*t.entry, 0, out.data(), t.entry->size) == t.entry->size;
    }
    if (t.host.empty() || !HostExists(t.host) || HostIsDir(t.host)) return false;
    HostFile* h = OpenShared(t.host, false, false);
    if (!h) return false;
    out.resize(size_t(OpenSize(*h)));
    bool ok;
    {
        std::lock_guard<std::mutex> io(h->io);
        Seek(h->fp, 0);
        ok = std::fread(out.data(), 1, out.size(), h->fp) == out.size();
    }
    CloseShared(h, false);
    return ok;
}

// exports

// GENERIC_WRITE, GENERIC_ALL, MAXIMUM_ALLOWED, WRITE_DAC/OWNER, DELETE, FILE_WRITE_DATA/APPEND/EA/ATTRIBUTES
constexpr uint32_t kWriteAccess = 0x520D0116u;

KERNEL_EXPORT(190, NtCreateFile, 9) {
    uint32_t handle_out = a[0], access = a[1], attrs = a[2], iosb = a[3], disposition = a[7], options = a[8];
    uint32_t root;
    std::string name = ObjectName(attrs, &root);
    Target t = Resolve(name, root);
    if (t.disc) return OpenOnDisc(t.entry, name, handle_out, iosb, disposition, options);
    const std::string& host = t.host;
    if (host.empty()) {
        LOGW("NtCreateFile: no mapping for %s", name.c_str());
        IoStatus(iosb, kObjectPathNotFound, 0);
        return kObjectPathNotFound;
    }
    std::error_code ec;
    bool exists = HostExists(host);
    bool is_dir = exists && HostIsDir(host);
    bool want_dir = options & 1;
    uint32_t info = 1;  // FILE_OPENED
    if (want_dir || is_dir) {
        if (!exists) {
            if (disposition == 1 || disposition == 4) {
                IoStatus(iosb, kObjectNameNotFound, 5);
                return kObjectNameNotFound;
            }
            fs::create_directories(host, ec);
            info = 2;
        } else if (disposition == 2) {
            IoStatus(iosb, kObjectNameCollision, 4);
            return kObjectNameCollision;
        }
        if (!want_dir && (options & 0x40)) {
            IoStatus(iosb, kFileIsADirectory, 0);
            return kFileIsADirectory;
        }
        auto f = std::make_shared<File>();
        f->host = host;
        f->xbox = Normalize(name);
        f->dir = true;
        W32(handle_out, NewHandle(f));
        IoStatus(iosb, kSuccess, info);
        return kSuccess;
    }
    bool empty = false;  // no bytes at first
    switch (disposition) {
        case 0:  // supersede
        case 5:  // overwrite if
            empty = true;
            info = exists ? 3 : 2;
            break;
        case 1:  // open
            if (!exists) {
                LOG_FIRST(200, "missing %s", name.c_str());
                IoStatus(iosb, kObjectNameNotFound, 5);
                return kObjectNameNotFound;
            }
            break;
        case 2:  // create
            if (exists) {
                IoStatus(iosb, kObjectNameCollision, 4);
                return kObjectNameCollision;
            }
            empty = true;
            info = 2;
            break;
        case 3:  // open if
            empty = !exists;
            info = exists ? 1 : 2;
            break;
        case 4:  // overwrite
            if (!exists) {
                IoStatus(iosb, kObjectNameNotFound, 5);
                return kObjectNameNotFound;
            }
            empty = true;
            info = 3;
            break;
        default:
            return kInvalidParameter;
    }
    // a file in a missing folder fails as on the console: XAPI probes saves with OPEN_ALWAYS
    if (!exists && !fs::is_directory(fs::path(host).parent_path(), ec)) {
        IoStatus(iosb, kObjectPathNotFound, 0);
        return kObjectPathNotFound;
    }
    // before the file is open: it reads the file itself
    std::shared_ptr<const std::vector<uint8_t>> mem;
    if (disposition == 1 || disposition == 3) mem = Patched(name);
    HostFile* hf = OpenShared(host, (access & kWriteAccess) != 0, empty);
    if (!hf) {
        LOGW("NtCreateFile: cannot open %s", host.c_str());
        IoStatus(iosb, kAccessDenied, 0);
        return kAccessDenied;
    }
    auto f = std::make_shared<File>();
    f->host = host;
    f->xbox = Normalize(name);
    f->hf = hf;
    f->mem = mem;
    f->delete_on_close = options & 0x1000;  // FILE_DELETE_ON_CLOSE
    f->async = !(options & 0x30);
    W32(handle_out, NewHandle(f));
    IoStatus(iosb, kSuccess, info);
    LOG_FIRST(400, "open %s", name.c_str());
    return kSuccess;
}

KERNEL_EXPORT(202, NtOpenFile, 6) {
    // same as create with FILE_OPEN
    uint32_t handle_out = a[0], attrs = a[2], iosb = a[3], options = a[5];
    uint32_t root;
    std::string name = ObjectName(attrs, &root);
    Target t = Resolve(name, root);
    if (t.disc) return OpenOnDisc(t.entry, name, handle_out, iosb, 1, options);
    const std::string& host = t.host;
    std::error_code ec;
    if (host.empty() || !HostExists(host)) {
        { static int n = 0; if (n++ < 40) LOGR("files: missing %s (open, host \"%s\")", name.c_str(), host.c_str()); }  // FABLE diagnostic
        IoStatus(iosb, kObjectNameNotFound, 5);
        return host.empty() ? kObjectPathNotFound : kObjectNameNotFound;
    }
    auto f = std::make_shared<File>();
    f->host = host;
    f->xbox = Normalize(name);
    f->dir = HostIsDir(host);
    if (!f->dir) {
        f->mem = Patched(name);  // before the file is open
        f->hf = OpenShared(host, (a[1] & kWriteAccess) != 0, false);
        if (!f->hf) return kAccessDenied;
    }
    f->async = !f->dir && !(options & 0x30);
    W32(handle_out, NewHandle(f));
    IoStatus(iosb, kSuccess, 1);
    return kSuccess;
}

// I/O completes before the call returns: the status block is written, then the file object, the event and the
// APC are signalled (GetOverlappedResult without an event waits on the file handle)
static uint32_t Finish(File& f, uint32_t status, uint32_t n, uint32_t event, uint32_t apc, uint32_t apc_ctx, uint32_t iosb) {
    IoStatus(iosb, status, n);
    SetEvent(f);
    Complete(event, apc, apc_ctx, iosb);
    return status;
}

static uint64_t Offset(File& f, uint32_t off) {
    int64_t o = off ? int64_t(R64(off)) : -1;
    return o >= 0 ? uint64_t(o) : f.pos;
}

// pages is the FILE_SEGMENT_ELEMENT array for scatter and gather, 0 for one buffer
static uint32_t Transfer(const Args& a, bool write, uint32_t pages) {
    uint32_t h = a[0], event = a[1], apc = a[2], apc_ctx = a[3], iosb = a[4], buf = a[5], len = a[6], off = a[7];
    auto f = FileFromHandle(h);
    if (!f || (!f->hf && !f->entry)) return kInvalidHandle;
    if (write && (f->entry || f->mem)) return kAccessDenied;
    ResetEvent(*f);
#ifdef __SWITCH__
    // The SD card takes up to 100 ms for a transfer on the console. The thread that waits for it must not keep the guest
    // lock: the others, the sound's mixer among them, stood still for as long (the game fills its cache on Z: while the
    // first movies play). Nor may it wait for the file with it.
    // The file's own lock is given back before the guest lock is taken again, as another thread may hold that one and
    // wait for the file.
    const bool unlocked = f->hf && !f->mem;
#else
    const bool unlocked = false;
#endif
    std::unique_lock<std::mutex> lock(f->hf ? f->hf->io : f->io, std::defer_lock);
    if (!unlocked) lock.lock();
    FILE* const fp = f->hf ? f->hf->fp : nullptr;
    if (f->hf && !fp) return kInvalidHandle;
    uint64_t pos = Offset(*f, off);
    if (fp && !f->mem && !unlocked) Seek(fp, pos);
    uint32_t n = 0;
#ifdef __SWITCH__
    auto transfer_unlocked = [&](void* data, uint32_t want) -> size_t {
        GilRelease others;
        std::lock_guard<std::mutex> file(f->hf->io);
        if (!f->hf->fp) return 0;
        Seek(f->hf->fp, pos + n);
        return write ? std::fwrite(data, 1, want, f->hf->fp) : std::fread(data, 1, want, f->hf->fp);
    };
#endif
    // a changed file: the bytes in memory instead
    auto from_mem = [&](void* to, uint32_t want) -> size_t {
        uint64_t at = pos + n, size = f->mem->size();
        size_t got = at < size ? size_t(std::min<uint64_t>(want, size - at)) : 0;
        if (got) std::memcpy(to, f->mem->data() + at, got);
        return got;
    };
    while (n < len) {
        uint32_t at = pages ? R32(pages + n / 0x1000 * 8) + n % 0x1000 : buf + n;
        // what is left: the Switch's bounce below cuts it into 1 MB pieces, which must not run past the buffer
        uint32_t chunk = pages ? std::min(len - n, 0x1000 - n % 0x1000) : len - n;
#ifdef __SWITCH__
        // guest memory is code memory here, which the file system's IPC refuses as a buffer: through the heap
        static thread_local std::vector<uint8_t> bounce;
        chunk = std::min<uint32_t>(chunk, 1u << 20);
        bounce.resize(chunk);
        if (write) std::memcpy(bounce.data(), HostPtr(at), chunk);
        size_t done = unlocked ? transfer_unlocked(bounce.data(), chunk)
                      : f->mem ? from_mem(bounce.data(), chunk)
                      : f->entry ? MountedDisc()->Read(*f->entry, pos + n, bounce.data(), chunk)
                      : write  ? std::fwrite(bounce.data(), 1, chunk, fp)
                               : std::fread(bounce.data(), 1, chunk, fp);
        if (!write) std::memcpy(HostPtr(at), bounce.data(), done);
#else
        size_t done = f->mem   ? from_mem(HostPtr(at), chunk)
                      : f->entry ? MountedDisc()->Read(*f->entry, pos + n, HostPtr(at), chunk)
                      : write  ? std::fwrite(HostPtr(at), 1, chunk, fp)
                               : std::fread(HostPtr(at), 1, chunk, fp);
#endif
        n += uint32_t(done);
        if (done < chunk) break;
    }
    f->pos = pos + n;
    if (logx::kVerbose) {
        // MVP05: every transfer with a hash of its bytes, to compare a run with another platform's line by line
        uint32_t hash = 2166136261u;
        if (!pages)
            for (uint32_t i = 0; i < n; i++) hash = (hash ^ static_cast<const uint8_t*>(HostPtr(buf))[i]) * 16777619u;
        LOGD("%s %s at %llX: %u of %u to %08X, fnv %08X", write ? "write" : "read", f->xbox.c_str(),
             (unsigned long long)pos, n, len, buf, hash);
    }
    if (write && n < len) return Finish(*f, 0xC000007F, n, event, apc, apc_ctx, iosb);  // disk full
    if (!write && len && !n) return Finish(*f, kEndOfFile, 0, event, apc, apc_ctx, iosb);
    uint32_t status = Finish(*f, kSuccess, n, event, apc, apc_ctx, iosb);
    return f->async ? kPending : status;
}

KERNEL_EXPORT(219, NtReadFile, 8) { return Transfer(a, false, 0); }
KERNEL_EXPORT(236, NtWriteFile, 8) { return Transfer(a, true, 0); }
// the buffer argument is an array of one page per element
KERNEL_EXPORT(220, NtReadFileScatter, 8) { return Transfer(a, false, a[5]); }
KERNEL_EXPORT(237, NtWriteFileGather, 8) { return Transfer(a, true, a[5]); }

KERNEL_EXPORT(211, NtQueryInformationFile, 5) {
    uint32_t h = a[0], iosb = a[1], out = a[2], len = a[3], cls = a[4];
    auto f = FileFromHandle(h);
    if (!f) return kInvalidHandle;
    std::error_code ec;
    uint64_t size = f->dir ? 0 : f->entry ? f->entry->size : HostSize(f->host, ec);
    if (f->mem) size = f->mem->size();
    if (ec) LOG_FIRST(8, "NtQueryInformationFile: no size for %s (%s)", f->host.string().c_str(), ec.message().c_str());
    LOGD("query %s class %u: size %llu", f->xbox.c_str(), cls, (unsigned long long)size);
    std::memset(HostPtr(out), 0, len);
    switch (cls) {
        case 4: {  // FileBasicInformation
            uint64_t t = f->entry ? MountedDisc()->Time() : HostTime(f->host);
            for (int i = 0; i < 4; i++) W64(out + i * 8, t);
            W32(out + 0x20, f->dir ? 0x10 : 0x80);
            IoStatus(iosb, kSuccess, 0x28);
            return kSuccess;
        }
        case 5:  // FileStandardInformation
            W64(out, (size + 0xFFF) & ~0xFFFull);
            W64(out + 8, size);
            W32(out + 0x10, 1);  // NumberOfLinks
            G<uint8_t>(out + 0x15) = f->dir;  // Directory, after DeletePending
            IoStatus(iosb, kSuccess, 0x18);
            return kSuccess;
        case 14:  // FilePositionInformation
            W64(out, f->pos);
            IoStatus(iosb, kSuccess, 8);
            return kSuccess;
        case 34:  // FileNetworkOpenInformation
            if (f->mem) FillNetworkInfo(out, f->entry ? MountedDisc()->Time() : HostTime(f->host), size, false);
            else if (f->entry) FillNetworkInfo(out, *f->entry);
            else FillNetworkInfo(out, f->host);
            IoStatus(iosb, kSuccess, 0x38);
            return kSuccess;
        case 22:  // FileModeInformation
        case 16:
            IoStatus(iosb, kSuccess, 4);
            return kSuccess;
        default:
            LOG_FIRST(8, "NtQueryInformationFile: class %u", cls);
            return kInvalidParameter;
    }
}

// the card renames no open file: closed for the moment of it
static bool RenameHost(HostFile* h, const fs::path& from, const fs::path& to) {
    std::lock_guard<std::mutex> open(g_open_lock);
    std::error_code ec;
    if (!h) {
        fs::rename(from, to, ec);
        return !ec;
    }
    if (OpenKey(to) != h->key && FindOpen(to)) return false;
    std::lock_guard<std::mutex> io(h->io);
    if (h->fp) std::fclose(h->fp);
    fs::rename(h->path, to, ec);
    if (!ec) {
        auto node = g_open.extract(h->key);
        h->path = to;
        node.key() = h->key = OpenKey(to);
        g_open.insert(std::move(node));
    }
    h->fp = std::fopen(h->path.string().c_str(), h->writable ? "r+b" : "rb");
    if (!h->fp) LOGE("files: %s lost while renaming it", h->path.string().c_str());
    return !ec && h->fp;
}

KERNEL_EXPORT(226, NtSetInformationFile, 5) {
    uint32_t h = a[0], iosb = a[1], in = a[2], cls = a[4];
    auto f = FileFromHandle(h);
    if (!f) return kInvalidHandle;
    if (f->entry && cls != 14 && cls != 4) return kAccessDenied;
    std::error_code ec;
    switch (cls) {
        case 14:  // position
            f->pos = R64(in);
            break;
        case 19:  // allocation: only a size below the end of file cuts it
        case 20:  // end of file
            if (f->hf && (cls == 20 || R64(in) < OpenSize(*f->hf)) && !ResizeOpen(*f->hf, R64(in))) {
                LOGW("files: cannot set the size of %s", f->host.string().c_str());
                return kAccessDenied;
            }
            break;
        case 13:  // disposition
            f->delete_on_close = G<uint8_t>(in) != 0;
            break;
        case 10: {  // rename: ReplaceIfExists, RootDirectory, FileName (ANSI_STRING inline)
            uint32_t root = R32(in + 4);
            std::string target = ReadAnsiString(in + 8);
            std::string host = ResolvePath(target, root);
            if (host.empty()) return kObjectPathNotFound;
            if (!RenameHost(f->hf, f->host, host)) return kAccessDenied;
            f->host = host;
            break;
        }
        case 4:  // basic, times and attributes are not kept
            break;
        default:
            LOG_FIRST(8, "NtSetInformationFile: class %u", cls);
            return kInvalidParameter;
    }
    IoStatus(iosb, kSuccess, 0);
    return kSuccess;
}

// the volume information every drive reports; the bytes written go to *written
static uint32_t VolumeInformation(uint32_t out, uint32_t len, uint32_t cls, uint32_t* written) {
    std::memset(HostPtr(out), 0, len);
    switch (cls) {
        case 3:  // FileFsSizeInformation: 16 GiB total, 8 GiB free in 16 KiB units
            W64(out, 0x100000);
            W64(out + 8, 0x80000);
            W32(out + 0x10, 32);
            W32(out + 0x14, 512);
            *written = 0x18;
            return kSuccess;
        case 7:  // FileFsFullSizeInformation
            W64(out, 0x100000);
            W64(out + 8, 0x80000);
            W64(out + 0x10, 0x80000);
            W32(out + 0x18, 32);
            W32(out + 0x1C, 512);
            *written = 0x20;
            return kSuccess;
        case 1:  // FileFsVolumeInformation
            W32(out + 8, 0x12345678);  // VolumeSerialNumber
            *written = 0x18;
            return kSuccess;
        case 5:  // FileFsAttributeInformation: attributes, max name, name length, "FATX"
            W32(out, 0);
            W32(out + 4, 42);
            W32(out + 8, 4);
            std::memcpy(HostPtr(out + 12), "FATX", 4);
            *written = 16;
            return kSuccess;
        default:
            LOG_FIRST(8, "volume information: class %u", cls);
            return kInvalidParameter;
    }
}

KERNEL_EXPORT(218, NtQueryVolumeInformationFile, 5) {
    uint32_t iosb = a[1], written = 0;
    uint32_t st = VolumeInformation(a[2], a[3], a[4], &written);
    if (st == kSuccess) IoStatus(iosb, kSuccess, written);
    return st;
}

// FABLE: IoQueryVolumeInformation(FileObject, FsInformationClass, Length, FsInformation, ReturnedLength), which XAPI
// calls on the object ObReferenceObjectByHandle gave it: the same answers as NtQueryVolumeInformationFile
KERNEL_EXPORT(76, IoQueryVolumeInformation, 5) {
    uint32_t written = 0;
    uint32_t st = VolumeInformation(a[3], a[2], a[1], &written);
    if (st == kSuccess && a[4]) W32(a[4], written);
    return st;
}

KERNEL_EXPORT(207, NtQueryDirectoryFile, 10) {
    uint32_t h = a[0], event = a[1], apc = a[2], apc_ctx = a[3], iosb = a[4], out = a[5], len = a[6], cls = a[7],
             mask = a[8], restart = a[9];
    auto f = FileFromHandle(h);
    if (!f || !f->dir) return kInvalidHandle;
    if (cls != 1) {
        LOG_FIRST(8, "NtQueryDirectoryFile: class %u", cls);
        return kInvalidParameter;
    }
    std::string pat = mask ? ReadAnsiString(mask) : "*";
    if (!f->listed || (restart & 0xFF)) {
        f->entries.clear();
        f->disc_entries.clear();
        if (f->entry) {
            for (const Disc::Entry& e : f->entry->children)
                if (WildMatch(pat, e.name)) f->disc_entries.push_back(&e);
        } else {
            std::error_code ec;
            for (auto& e : fs::directory_iterator(f->host, ec))
                if (WildMatch(pat, e.path().filename().string())) f->entries.push_back(e);
            std::sort(f->entries.begin(), f->entries.end());
        }
        f->next = 0;
        f->listed = true;
    }
    if (f->next >= (f->entry ? f->disc_entries.size() : f->entries.size())) {
        IoStatus(iosb, kNoMoreFiles, 0);
        return f->next == 0 ? kNoSuchFile : kNoMoreFiles;
    }
    size_t i = f->next++;
    std::string fname = f->entry ? f->disc_entries[i]->name : f->entries[i].path().filename().string();
    uint32_t need = 0x40 + uint32_t(fname.size());
    if (len < need) return kBufferTooSmall;
    std::memset(HostPtr(out), 0, need);
    // times, sizes and attributes sit at the same place
    if (f->entry) FillNetworkInfo(out + 8, *f->disc_entries[i]);
    else FillNetworkInfo(out + 8, f->entries[i].path());
    // FILE_DIRECTORY_INFORMATION has EndOfFile before AllocationSize, the reverse of the network info
    W32(out + 0x38, R32(out + 8 + 0x30));
    uint64_t alloc = R64(out + 8 + 0x20), eof = R64(out + 8 + 0x28);
    W64(out + 0x28, eof);
    W64(out + 0x30, alloc);
    W32(out + 0x3C, uint32_t(fname.size()));
    std::memcpy(HostPtr(out + 0x40), fname.data(), fname.size());
    IoStatus(iosb, kSuccess, need);
    Complete(event, apc, apc_ctx, iosb);
    return kSuccess;
}

KERNEL_EXPORT(210, NtQueryFullAttributesFile, 2) {
    std::string name = ReadAnsiString(R32(a[0] + 4));
    Target t = Resolve(name, R32(a[0]));
    std::error_code ec;
    if (t.disc ? !t.entry : t.host.empty() || !HostExists(t.host)) {
        LOG_FIRST(200, "missing %s", name.c_str());
        return kObjectNameNotFound;
    }
    if (auto mem = Patched(name)) FillNetworkInfo(a[1], t.disc ? MountedDisc()->Time() : HostTime(t.host), mem->size(), false);
    else if (t.disc) FillNetworkInfo(a[1], *t.entry);
    else FillNetworkInfo(a[1], t.host);
    return kSuccess;
}

KERNEL_EXPORT(195, NtDeleteFile, 1) {
    std::string host = ResolvePath(ReadAnsiString(R32(a[0] + 4)), R32(a[0]));
    std::error_code ec;
    if (host.empty()) return kObjectNameNotFound;
    {
        std::lock_guard<std::mutex> open(g_open_lock);
        if (HostFile* h = FindOpen(host)) {  // goes when its last handle closes
            h->remove = true;
            return kSuccess;
        }
    }
    if (!fs::remove(host, ec)) return kObjectNameNotFound;
    return kSuccess;
}

KERNEL_EXPORT(198, NtFlushBuffersFile, 2) {
    if (auto f = FileFromHandle(a[0]))
        if (f->hf) {
            std::lock_guard<std::mutex> io(f->hf->io);
            if (f->hf->fp) std::fflush(f->hf->fp);
        }
    IoStatus(a[1], kSuccess, 0);
    return kSuccess;
}

KERNEL_EXPORT(200, NtFsControlFile, 10) {
    IoStatus(a[4], kSuccess, 0);
    return kSuccess;
}

KERNEL_EXPORT(196, NtDeviceIoControlFile, 10) {
    uint32_t iosb = a[4], code = a[5], out = a[8], out_len = a[9];
    LOG_FIRST(16, "NtDeviceIoControlFile: code %08X", code);
    if (out && out_len) std::memset(HostPtr(out), 0, out_len);
    if (code == 0x70000 && out_len >= 0x18) {  // IOCTL_DISK_GET_DRIVE_GEOMETRY
        W64(out, 1000);
        W32(out + 8, 12);
        W32(out + 12, 255);
        W32(out + 16, 63);
        W32(out + 20, 512);
    }
    IoStatus(iosb, kSuccess, out_len);
    return kSuccess;
}

KERNEL_EXPORT(67, IoCreateSymbolicLink, 2) {
    CreateSymbolicLink(ReadAnsiString(a[0]), ReadAnsiString(a[1]));
    return kSuccess;
}

KERNEL_EXPORT(69, IoDeleteSymbolicLink, 1) {
    return DeleteSymbolicLink(ReadAnsiString(a[0])) ? kSuccess : kObjectNameNotFound;
}

KERNEL_EXPORT(203, NtOpenSymbolicLinkObject, 2) {
    std::string name = ObjectName(a[1]);
    std::string target = QuerySymbolicLink(name);
    if (target.empty()) return kObjectNameNotFound;
    auto l = std::make_shared<Link>();
    l->target = target;
    W32(a[0], NewHandle(l));
    return kSuccess;
}

KERNEL_EXPORT(215, NtQuerySymbolicLinkObject, 3) {
    ObjectRef o = FromHandle(a[0]);
    if (!o || o->type != ObjType::SymLink) return kInvalidHandle;
    auto& t = static_cast<Link&>(*o).target;
    uint32_t str = a[1];
    uint16_t maxlen = R16(str + 2);
    if (a[2]) W32(a[2], uint32_t(t.size()));
    if (t.size() > maxlen) return kBufferTooSmall;
    std::memcpy(HostPtr(R32(str + 4)), t.data(), t.size());
    W16(str, uint16_t(t.size()));
    return kSuccess;
}

}  // namespace kernel
