// The menus' definitions, Data\CompiledDefs\xfrontend.bin (title) and game.bin (pause menu, among all else):
//   u8 0, u32, u32 (the same as names.bin has), u32 count
//   count entries of {u32 the type's name in names.bin, u32 hash of the entry's name, u32 number within its type}
//   u32 blocks (the last one only marks the end), blocks x {u32 first entry, u32 offset}, u32 size of all blocks
//   the blocks, zlib streams of at most 32 KB each: a u16 offset per entry, then the entries' records
// A menu record: its name, 01 xx 01 00 00, then fields of a tag byte and a value: 0B the type, 85 the children (entry
// indices), 16, 13 the label (UTF-16; a TEXT_ key or plain text), D8 the states with their positions (31 x, A7 y)
// ... 07 the action. See MENU.md.
#include "game/menu_defs.h"

#include <algorithm>
#include <cstring>
#include <map>
#include <string>

namespace fable_menu {

namespace {

using Bytes = std::vector<uint8_t>;

struct Bad {
    const char* why;
};

uint32_t Get32(const Bytes& b, size_t at) {
    if (at + 4 > b.size()) throw Bad{"cut short"};
    return b[at] | uint32_t(b[at + 1]) << 8 | uint32_t(b[at + 2]) << 16 | uint32_t(b[at + 3]) << 24;
}
void Put32(Bytes& b, size_t at, uint32_t v) {
    if (at + 4 > b.size()) throw Bad{"cut short"};
    for (int i = 0; i < 4; i++) b[at + i] = uint8_t(v >> (8 * i));
}
void Add32(Bytes& b, uint32_t v) {
    for (int i = 0; i < 4; i++) b.push_back(uint8_t(v >> (8 * i)));
}

// the game's name hash (0x1B0B0): CRC-32 without its inversions
uint32_t NameHash(const std::string& s) {
    uint32_t h = 0;
    for (uint8_t c : s) {
        h ^= c;
        for (int i = 0; i < 8; i++) h = h >> 1 ^ (h & 1 ? 0xEDB88320u : 0);
    }
    return h;
}

// zlib stream to bytes (RFC 1950, 1951)
class Inflate {
public:
    Inflate(const uint8_t* p, size_t n, size_t most) : p_(p), n_(n), most_(most) {}
    Bytes Run() {
        if (n_ < 6 || (p_[0] & 15) != 8 || (p_[0] * 256 + p_[1]) % 31 || p_[1] & 0x20) throw Bad{"no zlib stream"};
        at_ = 2;
        bool last;
        do {
            last = Bits(1);
            switch (Bits(2)) {
                case 0: Stored(); break;
                case 1: Fixed(); break;
                case 2: Dynamic(); break;
                default: throw Bad{"bad block"};
            }
        } while (!last);
        return std::move(out_);
    }

private:
    struct Code {
        uint16_t count[16] = {};
        uint16_t symbol[288] = {};
        void Build(const uint8_t* len, int n) {
            for (int i = 0; i < n; i++) count[len[i]]++;
            count[0] = 0;
            uint16_t offs[16] = {};
            for (int i = 1; i < 15; i++) offs[i + 1] = uint16_t(offs[i] + count[i]);
            for (int i = 0; i < n; i++)
                if (len[i]) symbol[offs[len[i]]++] = uint16_t(i);
        }
    };
    uint32_t Bits(int n) {
        while (have_ < n) {
            if (at_ >= n_) throw Bad{"stream cut short"};
            hold_ |= uint32_t(p_[at_++]) << have_;
            have_ += 8;
        }
        uint32_t v = hold_ & ((1u << n) - 1);
        hold_ >>= n;
        have_ -= n;
        return v;
    }
    int Symbol(const Code& c) {
        int code = 0, first = 0, index = 0;
        for (int len = 1; len <= 15; len++) {
            code |= int(Bits(1));
            int count = c.count[len];
            if (code - count < first) return c.symbol[index + (code - first)];
            index += count;
            first = (first + count) << 1;
            code <<= 1;
        }
        throw Bad{"bad code"};
    }
    void Put(uint8_t b) {
        if (out_.size() >= most_) throw Bad{"block too large"};
        out_.push_back(b);
    }
    void Stored() {
        hold_ = 0;
        have_ = 0;
        if (at_ + 4 > n_) throw Bad{"stream cut short"};
        uint32_t len = p_[at_] | p_[at_ + 1] << 8;
        at_ += 4;
        if (at_ + len > n_) throw Bad{"stream cut short"};
        for (uint32_t i = 0; i < len; i++) Put(p_[at_++]);
    }
    void Fixed() {
        uint8_t len[288];
        for (int i = 0; i < 288; i++) len[i] = i < 144 ? 8 : i < 256 ? 9 : i < 280 ? 7 : 8;
        Code lit, dist;
        lit.Build(len, 288);
        std::memset(len, 5, 30);
        dist.Build(len, 30);
        Codes(lit, dist);
    }
    void Dynamic() {
        static const uint8_t order[19] = {16, 17, 18, 0, 8, 7, 9, 6, 10, 5, 11, 4, 12, 3, 13, 2, 14, 1, 15};
        int nlen = int(Bits(5)) + 257, ndist = int(Bits(5)) + 1, ncode = int(Bits(4)) + 4;
        if (nlen > 286 || ndist > 30) throw Bad{"bad block"};
        uint8_t len[320] = {};
        for (int i = 0; i < ncode; i++) len[order[i]] = uint8_t(Bits(3));
        Code lens;
        lens.Build(len, 19);
        std::memset(len, 0, sizeof(len));
        for (int i = 0; i < nlen + ndist;) {
            int s = Symbol(lens);
            if (s < 16) {
                len[i++] = uint8_t(s);
                continue;
            }
            uint8_t v = 0;
            if (s == 16) {
                if (!i) throw Bad{"bad lengths"};
                v = len[i - 1];
            }
            int rep = s == 16 ? 3 + int(Bits(2)) : s == 17 ? 3 + int(Bits(3)) : 11 + int(Bits(7));
            if (i + rep > nlen + ndist) throw Bad{"bad lengths"};
            while (rep--) len[i++] = v;
        }
        Code lit, dist;
        lit.Build(len, nlen);
        dist.Build(len + nlen, ndist);
        Codes(lit, dist);
    }
    void Codes(const Code& lit, const Code& dist) {
        static const uint16_t lbase[29] = {3,  4,  5,  6,  7,  8,  9,  10, 11,  13,  15,  17,  19,  23, 27,
                                           31, 35, 43, 51, 59, 67, 83, 99, 115, 131, 163, 195, 227, 258};
        static const uint8_t lext[29] = {0, 0, 0, 0, 0, 0, 0, 0, 1, 1, 1, 1, 2, 2, 2, 2, 3, 3, 3, 3, 4, 4, 4, 4, 5, 5, 5, 5, 0};
        static const uint16_t dbase[30] = {1,   2,   3,   4,   5,   7,    9,    13,   17,   25,   33,   49,   65,    97,    129,
                                           193, 257, 385, 513, 769, 1025, 1537, 2049, 3073, 4097, 6145, 8193, 12289, 16385, 24577};
        for (;;) {
            int s = Symbol(lit);
            if (s < 256) {
                Put(uint8_t(s));
                continue;
            }
            if (s == 256) return;
            s -= 257;
            if (s >= 29) throw Bad{"bad code"};
            uint32_t len = lbase[s] + Bits(lext[s]);
            s = Symbol(dist);
            if (s >= 30) throw Bad{"bad code"};
            size_t back = dbase[s] + Bits(s < 2 ? 0 : s / 2 - 1);
            if (back > out_.size()) throw Bad{"bad distance"};
            while (len--) Put(out_[out_.size() - back]);
        }
    }
    const uint8_t* p_;
    size_t n_, most_, at_ = 0;
    uint32_t hold_ = 0;
    int have_ = 0;
    Bytes out_;
};

// a zlib stream of one stored block
void Store(Bytes& out, const Bytes& data) {
    uint32_t n = uint32_t(data.size()), a = 1, b = 0;
    out.insert(out.end(), {0x78, 0x01, 0x01, uint8_t(n), uint8_t(n >> 8), uint8_t(~n), uint8_t(~n >> 8)});
    out.insert(out.end(), data.begin(), data.end());
    for (uint8_t c : data) {
        a = (a + c) % 65521;
        b = (b + a) % 65521;
    }
    uint32_t sum = b << 16 | a;
    for (int i = 3; i >= 0; i--) out.push_back(uint8_t(sum >> (8 * i)));
}

constexpr size_t kBlock = 0x8000;  // the game unpacks into a buffer of this size (0x2E1EB)

// a menu record's parts, each checked by its tag
size_t Children(const Bytes& d) {
    size_t at = 0;
    while (at < d.size() && d[at]) at++;
    at += 6;  // the name's end, 01 xx 01 00 00
    if (at + 10 > d.size() || d[at] != 0x0B || d[at + 5] != 0x85) throw Bad{"record: type"};
    return at + 6;
}
size_t AfterChildren(const Bytes& d) {
    size_t at = Children(d);
    uint32_t n = Get32(d, at);
    if (n > 1000 || at + 4 + n * 4 + 7 > d.size()) throw Bad{"record: children"};
    at += 4 + n * 4;
    if (d[at] != 0x16 || d[at + 5] != 0x13) throw Bad{"record: label"};
    return at;
}
void SetChildren(Bytes& d, const std::vector<uint32_t>& kids) {
    size_t at = Children(d), end = AfterChildren(d);
    Bytes list;
    Add32(list, uint32_t(kids.size()));
    for (uint32_t k : kids) Add32(list, k);
    d.erase(d.begin() + at, d.begin() + end);
    d.insert(d.begin() + at, list.begin(), list.end());
}
std::vector<uint32_t> GetChildren(const Bytes& d) {
    size_t at = Children(d);
    AfterChildren(d);
    std::vector<uint32_t> kids;
    for (uint32_t i = 0, n = Get32(d, at); i < n; i++) kids.push_back(Get32(d, at + 4 + i * 4));
    return kids;
}
size_t LabelEnd(const Bytes& d) {
    size_t at = AfterChildren(d) + 6;
    while (at + 2 <= d.size() && (d[at] || d[at + 1])) at += 2;
    at += 2;
    if (at + 5 > d.size() || d[at] != 0xF0) throw Bad{"record: label end"};
    return at;
}
void SetLabel(Bytes& d, const char* text) {
    size_t at = AfterChildren(d) + 6, end = LabelEnd(d);
    Bytes s;
    for (const char* c = text; *c; c++) s.insert(s.end(), {uint8_t(*c), 0});
    s.insert(s.end(), {0, 0});
    d.erase(d.begin() + at, d.begin() + end);
    d.insert(d.begin() + at, s.begin(), s.end());
    // the number of a text in the game's text bank, which goes before the label
    if (d.size() < 20 || d[d.size() - 20] != 0x36) throw Bad{"record: text number"};
    Put32(d, d.size() - 19, 0);
}
// every state's position but the unused ones' (0, 0)
void SetPosition(Bytes& d, float x, float y) {
    constexpr size_t kState = 62;  // 02 u32, 31 x, A7 y ... 76 u16, DA u32
    size_t at = LabelEnd(d);
    while (at < d.size() && d[at] != 0xD8) at += 5;  // a tag and four bytes each
    uint32_t n = Get32(d, at + 1);
    at += 5;
    if (!n || n > 64) throw Bad{"record: states"};
    uint32_t bx, by;
    std::memcpy(&bx, &x, 4);
    std::memcpy(&by, &y, 4);
    for (uint32_t i = 0; i < n; i++, at += kState) {
        if (at + kState > d.size() || d[at] != 0x02 || d[at + 5] != 0x31 || d[at + 10] != 0xA7) throw Bad{"record: state"};
        if (n > 1 && !Get32(d, at + 6) && !Get32(d, at + 11)) continue;
        Put32(d, at + 6, bx);
        Put32(d, at + 11, by);
    }
}
// a pause menu list's children that are no rows (title, prompts, backdrop): 7A count, their places among the children
void SetNoRows(Bytes& d, uint32_t from, uint32_t to) {
    size_t at = LabelEnd(d);
    while (at < d.size() && d[at] != 0xD8) at += 5;
    at += 5 + size_t(Get32(d, at + 1)) * 62 + 11 * 2;  // the states, eleven flags of a tag and a byte
    if (at + 10 > d.size() || d[at] != 0x96 || d[at + 5] != 0x7A) throw Bad{"record: rows"};
    at += 6;
    uint32_t n = Get32(d, at);
    if (n > 100 || at + 4 + n * 4 >= d.size() || d[at + 4 + n * 4] != 0x6A) throw Bad{"record: rows"};
    Bytes list;
    Add32(list, to - from);
    for (uint32_t i = from; i < to; i++) Add32(list, i);
    d.erase(d.begin() + at, d.begin() + at + 4 + n * 4);
    d.insert(d.begin() + at, list.begin(), list.end());
}
void SetAction(Bytes& d, uint32_t action) {
    if (d.size() < 50 || d[d.size() - 50] != 0x07) throw Bad{"record: action"};
    Put32(d, d.size() - 49, action);
}

struct Entry {
    uint32_t type, name, number;
    Bytes data;
    bool changed = false;
};

class Defs {
public:
    Defs(const Bytes& f, const char* menu) {
        uint32_t count = Get32(f, 9);
        if (count > 0x10000) throw Bad{"entry count"};
        head_.assign(f.begin(), f.begin() + 9);
        for (uint32_t i = 0; i < count; i++)
            entries_.push_back({Get32(f, 13 + i * 12), Get32(f, 17 + i * 12), Get32(f, 21 + i * 12), {}});
        size_t at = 13 + size_t(count) * 12;
        uint32_t blocks = Get32(f, at);
        if (blocks < 2 || blocks > 0x1000) throw Bad{"block count"};
        size_t table = at + 4, base = table + blocks * 8 + 4;
        if (base > f.size() || base + Get32(f, base - 4) != f.size()) throw Bad{"size"};
        for (uint32_t k = 0; k + 1 < blocks; k++) {
            uint32_t first = Get32(f, table + k * 8), from = Get32(f, table + k * 8 + 4);
            uint32_t next = Get32(f, table + k * 8 + 8), to = Get32(f, table + k * 8 + 12);
            if (first >= next || next > count || from >= to || base + to > f.size()) throw Bad{"block table"};
            Bytes b = Inflate(f.data() + base + from, to - from, kBlock).Run();
            blocks_.push_back({first, next, Bytes(f.begin() + base + from, f.begin() + base + to)});
            uint32_t n = next - first;
            if (b.size() < n * 2) throw Bad{"block"};
            auto off = [&](uint32_t j) { return j < n ? size_t(b[j * 2] | b[j * 2 + 1] << 8) : b.size(); };
            for (uint32_t j = 0; j < n; j++) {
                if (off(j) > off(j + 1) || off(j + 1) > b.size()) throw Bad{"record table"};
                entries_[first + j].data.assign(b.begin() + off(j), b.begin() + off(j + 1));
            }
        }
        for (uint32_t i = 0; i < count; i++)
            if (entries_[i].name == NameHash(menu) && Name(entries_[i].data) == menu) type_ = entries_[i].type;
        for (uint32_t i = 0; i < count; i++) {
            if (entries_[i].type != type_) continue;
            by_name_[Name(entries_[i].data)] = i;
            number_ = std::max(number_, entries_[i].number + 1);
        }
        Find(menu);
    }

    uint32_t Find(const std::string& name) const {
        auto it = by_name_.find(name);
        if (it == by_name_.end()) throw Bad{"an entry is missing"};
        return it->second;
    }
    Bytes& Data(uint32_t i) {
        entries_[i].changed = true;
        return entries_[i].data;
    }
    std::vector<uint32_t> Children(uint32_t i) const { return GetChildren(entries_[i].data); }

    // a new entry with another one's record
    uint32_t Clone(const char* from, const std::string& name) {
        const Bytes& src = entries_[Find(from)].data;
        Bytes d(name.begin(), name.end());
        d.insert(d.end(), src.begin() + std::strlen(from), src.end());
        entries_.push_back({type_, NameHash(name), number_++, std::move(d), true});
        uint32_t i = uint32_t(entries_.size() - 1);
        by_name_[name] = i;
        return i;
    }

    Bytes Write() const {
        Bytes out = head_, table, data;
        Add32(out, uint32_t(entries_.size()));
        for (const Entry& e : entries_) {
            Add32(out, e.type);
            Add32(out, e.name);
            Add32(out, e.number);
        }
        uint32_t blocks = 0;
        auto old = blocks_.begin();
        for (size_t i = 0; i < entries_.size();) {
            // a block without a change goes as it is; the others end where theirs did, or sooner when full
            while (old != blocks_.end() && old->next <= i) old++;
            size_t end = old != blocks_.end() ? old->next : entries_.size();
            if (old != blocks_.end() && old->first == i &&
                std::none_of(entries_.begin() + i, entries_.begin() + end, [](const Entry& e) { return e.changed; })) {
                Add32(table, uint32_t(i));
                Add32(table, uint32_t(data.size()));
                data.insert(data.end(), old->packed.begin(), old->packed.end());
                blocks++;
                i = end;
                continue;
            }
            size_t first = i, size = 0;
            while (i < end && size + entries_[i].data.size() + 2 <= kBlock - 0x10) size += entries_[i++].data.size() + 2;
            if (i == first) throw Bad{"record too large"};
            Bytes b;
            size_t off = (i - first) * 2;
            for (size_t j = first; j < i; j++) {
                b.push_back(uint8_t(off));
                b.push_back(uint8_t(off >> 8));
                off += entries_[j].data.size();
            }
            for (size_t j = first; j < i; j++) b.insert(b.end(), entries_[j].data.begin(), entries_[j].data.end());
            Add32(table, uint32_t(first));
            Add32(table, uint32_t(data.size()));
            blocks++;
            Store(data, b);
        }
        Add32(table, uint32_t(entries_.size()));
        Add32(table, uint32_t(data.size()));
        Add32(out, blocks + 1);
        out.insert(out.end(), table.begin(), table.end());
        Add32(out, uint32_t(data.size()));
        out.insert(out.end(), data.begin(), data.end());
        return out;
    }

private:
    static std::string Name(const Bytes& d) {
        std::string s;
        for (uint8_t c : d) {
            if (!c) break;
            s += char(c);
        }
        return s;
    }
    struct Block {
        uint32_t first, next;
        Bytes packed;
    };
    std::vector<Block> blocks_;
    Bytes head_;
    std::vector<Entry> entries_;
    std::map<std::string, uint32_t> by_name_;
    uint32_t type_ = 0, number_ = 0;
};

struct Builder {
    Defs& defs;
    int serial = 0;
    std::string Next() { return "UI_SWITCH_ENTRY_" + std::to_string(++serial); }

    uint32_t Text(const char* from, const char* text) {
        uint32_t i = defs.Clone(from, Next());
        SetLabel(defs.Data(i), text);
        return i;
    }
    // a button as the title menu's own "Options"
    uint32_t Button(const char* text, uint32_t action, float x, float y) {
        uint32_t label = Text("UI_TEXT_OPTIONS", text);
        uint32_t box = defs.Clone("UI_OPTIONS_BUTTON", Next());
        SetChildren(defs.Data(box), {label, defs.Find("UI_BUTTON")});
        uint32_t i = defs.Clone("UI_FRONTEND_BUTTON_OPTIONS", Next());
        SetChildren(defs.Data(i), {box});
        SetAction(defs.Data(i), action);
        SetPosition(defs.Data(i), x, y);
        return i;
    }
    // a row as the Options page's "Vibration"; the values are the children, the first is value 0
    uint32_t Choice(const char* text, uint32_t action, float x, float y, const std::vector<uint32_t>& values,
                    bool first = false) {
        // the first row's label differs in a field (03), and stays grey without it
        uint32_t label = Text(first ? "UI_OPTIONS_SLIDER_TEXT_CAMERA_ROTATION" : "UI_OPTIONS_SLIDER_TEXT_VIBRATION", text);
        uint32_t pick = defs.Clone("UI_OPTIONS_VIBRATION_TEXT_SLIDER", Next());
        SetChildren(defs.Data(pick), values);
        SetAction(defs.Data(pick), action);
        uint32_t i = defs.Clone("UI_OPTIONS_TEXT_SLIDER_WHOLE_VIBRATION", Next());
        SetChildren(defs.Data(i), {label, defs.Find("UI_OPTIONS_TEXT_SLIDER_BUTTON_TABLES"), pick});
        SetPosition(defs.Data(i), x, y);
        return i;
    }
    // a page as the Options page, with another list, title and prompts
    void Page(const char* name, const char* title, const char* list_from, const std::vector<uint32_t>& rows,
              const char* prompts, std::vector<uint32_t> more = {}) {
        uint32_t list = defs.Clone(list_from, Next());
        SetChildren(defs.Data(list), rows);
        std::vector<uint32_t> kids{list, Text("UI_TEXT_OPTIONS_MENU_TITLE", title), defs.Find("UI_BLENDING_BACKGROUNDS_FORREST"),
                                   defs.Find("UI_TABLE_TITLE_WHOLE"), defs.Find(prompts)};
        kids.insert(kids.end(), more.begin(), more.end());
        SetChildren(defs.Data(defs.Clone("UI_FRONTEND_OPTIONS_MENU", name)), kids);
    }
    // the pages' rows, the first at x, y
    std::vector<uint32_t> Performance(float x, float y) {
        std::vector<uint32_t> on_off{defs.Find("UI_TEXT_OFF"), defs.Find("UI_TEXT_ON")};
        std::vector<uint32_t> scale{Text("UI_TEXT_OFF", "1x (480p)"), Text("UI_TEXT_OFF", "1.5x (720p)"), Text("UI_TEXT_OFF", "2x (960p)")};
        std::vector<uint32_t> rate{Text("UI_TEXT_OFF", "30 FPS"), Text("UI_TEXT_OFF", "60 FPS")};
        constexpr float kRow = 25;  // eight rows where the game's own pages have six, 30 apart
        return {Choice("Resolution", kRenderScale, x, y, scale, true),
                Choice("Framerate", kFramerate, x, y + kRow, rate),
                Choice("GPU Boost", kGpuBoost, x, y + kRow * 2, on_off),
                Choice("Fast Vertex Copy", kDrawCopy, x, y + kRow * 3, on_off),
                Choice("Reuse Constants", kReuseConstants, x, y + kRow * 4, on_off),
                Choice("Geometry Cache *", kGeometryCache, x, y + kRow * 5, on_off),
                Choice("State Tracking *", kStateTracking, x, y + kRow * 6, on_off),
                Choice("Partial Constants *", kConstantPush, x, y + kRow * 7, on_off)};
    }
    std::vector<uint32_t> Controls(float x, float y) {
        // value 0 is buttons_by_name = false
        return {Choice("Button Layout", kButtonLayout, x, y, {Text("UI_TEXT_OFF", "Xbox"), Text("UI_TEXT_OFF", "Nintendo")}, true)};
    }
    std::vector<uint32_t> Display(float x, float y) {
        return {Choice("Aspect Ratio", kAspectRatio, x, y, {Text("UI_TEXT_OFF", "Stretched"), Text("UI_TEXT_OFF", "4:3")}, true),
                Choice("Frame Generation", kFrameGeneration, x, y + 30, {defs.Find("UI_TEXT_OFF"), defs.Find("UI_TEXT_ON")})};
    }
    uint32_t Note(const char* text, float x, float y) {
        uint32_t i = Text("UI_OPTIONS_SLIDER_TEXT_VIBRATION", text);
        SetPosition(defs.Data(i), x, y);
        return i;
    }
    // the pause menu's entries hold what they open: a list (0 for none, then the entry only acts)
    uint32_t Entry(const char* from, const char* text, const char* about, uint32_t list, float x, float y) {
        uint32_t box = defs.Clone("UI_OPTIONS_BUTTON", Next());
        SetChildren(defs.Data(box), {Text("UI_TEXT_OPTIONS", text), defs.Find("UI_BUTTON")});
        std::vector<uint32_t> kids{defs.Find(list ? "UI_SELECTION_ARROW_RIGHT" : "UI_ACTION_ICON"), box};
        if (list) kids.push_back(list);
        // UI_OPTIONS_DESC, which breaks lines, shows no plain text: one line of the other kind at its place
        uint32_t line = Text("UI_OPTIONS_SUB", about);
        SetPosition(defs.Data(line), 95, 293);
        for (uint32_t k : {defs.Find("UI_RING_PIC_OPTIONS"), line, Text("UI_OPTIONS_SUB", text)})
            kids.push_back(k);
        uint32_t i = defs.Clone(from, Next());
        SetChildren(defs.Data(i), kids);
        SetPosition(defs.Data(i), x, y);
        return i;
    }
};

constexpr const char* kRestartNote = "* Restart the game to apply";
constexpr const char* kScaleNote = "480p = 640x480, 720p = 1280x720, 960p = 1280x960";
constexpr const char* kStretchedNote = "Stretched: fills the whole screen";
constexpr const char* kOriginalNote = "4:3: original Xbox picture, black bars at the sides";
constexpr const char* kFrameGenNote = "Frame Generation: 30 to 60 FPS, needs Lossless.dll";
constexpr const char* kXboxNote = "Xbox: A/B/X/Y by position";
constexpr const char* kNintendoNote = "Nintendo: A/B and X/Y swapped, as printed";

// the title menu (xfrontend.bin): a button after "Audio Options", those below move down a row (30)
void Title(Defs& defs) {
    Builder b{defs};
    uint32_t main = defs.Find("UI_FRONTEND_LIST_MAIN_MENU");
    std::vector<uint32_t> rows = defs.Children(main);
    auto at = std::find(rows.begin(), rows.end(), defs.Find("UI_FRONTEND_BUTTON_AUDIO_OPTIONS"));
    if (at == rows.end()) throw Bad{"no Audio Options"};
    rows.insert(at + 1, b.Button("Switch Settings", kOpenSettings, 0, 150));
    SetChildren(defs.Data(main), rows);
    SetPosition(defs.Data(defs.Find("UI_FRONTEND_BUTTON_LIVE_AWARE")), 0, 180);
    SetPosition(defs.Data(defs.Find("UI_FRONTEND_BUTTON_CREDITS")), 0, 210);

    // the categories, those that exist so far
    b.Page(kSettingsPage, "Switch Settings", "UI_FRONTEND_LIST_MAIN_MENU",
           {b.Button("Display", kOpenDisplay, 0, 0), b.Button("Performance", kOpenPerformance, 0, 30),
            b.Button("Controls", kOpenControls, 0, 60)}, "UI_HELPERS_KEYBOARD");
    b.Page(kDisplayPage, "Display", "UI_FRONTEND_LIST_OPTIONS_MENU", b.Display(-100, -50), "UI_HELPERS_OPTIONS",
           {b.Note(kStretchedNote, 132, 200), b.Note(kOriginalNote, 132, 225), b.Note(kFrameGenNote, 132, 250)});
    std::vector<uint32_t> perf = b.Performance(-100, -65);
    perf.push_back(b.Button("Reset to Default", kResetPerformance, 0, 138));
    b.Page(kPerformancePage, "Performance", "UI_FRONTEND_LIST_OPTIONS_MENU", perf, "UI_HELPERS_OPTIONS",
           {b.Note(kScaleNote, 132, 343), b.Note(kRestartNote, 132, 367)});
    b.Page(kControlsPage, "Controls", "UI_FRONTEND_LIST_OPTIONS_MENU", b.Controls(-100, -50), "UI_HELPERS_OPTIONS",
           {b.Note(kXboxNote, 132, 170), b.Note(kNintendoNote, 132, 195)});
}

// a list of the pause menu with our rows, as its Options
uint32_t PauseRows(Defs& defs, Builder& b, const char* title, std::vector<uint32_t> rows, const std::vector<uint32_t>& notes) {
    uint32_t screen = defs.Clone("UI_OPTIONS_SCREEN", b.Next());
    std::vector<uint32_t> kids{defs.Find("UI_BACK"), defs.Find("UI_ACCEPT"), b.Text("UI_TITLE_OPTIONS", title),
                               defs.Find("UI_TABLE_TITLE_WHOLE"), defs.Find("UI_OPTIONS_SCREEN_BACKDROP")};
    kids.insert(kids.end(), notes.begin(), notes.end());
    SetChildren(defs.Data(screen), kids);
    rows.push_back(screen);
    uint32_t list = defs.Clone("UI_OPTIONS_LIST", b.Next());
    SetChildren(defs.Data(list), rows);
    SetNoRows(defs.Data(list), uint32_t(rows.size() - 1), uint32_t(rows.size()));
    return list;
}

// the pause menu (game.bin): an entry after "Audio Options", those below move down a row (5, 25)
void Pause(Defs& defs) {
    Builder b{defs};
    uint32_t perf = PauseRows(defs, b, "Performance", b.Performance(56, -60),
                              {b.Note(kScaleNote, 65, 325), b.Note(kRestartNote, 65, 350)});
    uint32_t display = PauseRows(defs, b, "Display", b.Display(56, -60),
                                 {b.Note(kStretchedNote, 65, 300), b.Note(kOriginalNote, 65, 325), b.Note(kFrameGenNote, 65, 350)});
    uint32_t controls = PauseRows(defs, b, "Controls", b.Controls(56, -60),
                                  {b.Note(kXboxNote, 65, 325), b.Note(kNintendoNote, 65, 350)});

    uint32_t reset = b.Entry("UI_MENU_ENTRY_LOGIN", "Reset Performance", "Set all performance settings to their defaults.", 0, 20, 50);
    SetAction(defs.Data(reset), kResetPerformance);
    uint32_t list = defs.Clone("UI_XLIVE_LIST", b.Next());
    SetChildren(defs.Data(list), {b.Entry("UI_MENU_ENTRY_AUDIO_OPTIONS", "Display", "Shape of the picture and Frame Generation.", display, 5, -25),
                                  b.Entry("UI_MENU_ENTRY_AUDIO_OPTIONS", "Performance", "Resolution and speed of the Switch version.", perf, 10, 0),
                                  b.Entry("UI_MENU_ENTRY_AUDIO_OPTIONS", "Controls", "Layout of the A/B/X/Y buttons.", controls, 15, 25), reset, defs.Find("UI_SELECT_FOR_LIST"), defs.Find("UI_BACK_FOR_LIST"), b.Text("UI_TITLE_XLIVE", "Switch Settings")});
    SetNoRows(defs.Data(list), 4, 7);

    uint32_t main = defs.Find("UI_LIST_PAUSE_MENU");
    std::vector<uint32_t> rows = defs.Children(main);
    auto at = std::find(rows.begin(), rows.end(), defs.Find("UI_MENU_ENTRY_AUDIO_OPTIONS"));
    if (at == rows.end()) throw Bad{"no Audio Options"};
    rows.insert(at + 1, b.Entry("UI_MENU_ENTRY_AUDIO_OPTIONS", "Switch Settings", "Settings of the Switch version.", list, 10, 50));
    SetChildren(defs.Data(main), rows);
    SetNoRows(defs.Data(main), uint32_t(rows.size() - 3), uint32_t(rows.size()));
    SetPosition(defs.Data(defs.Find("UI_MENU_ENTRY_XLIVE")), 15, 75);
    SetPosition(defs.Data(defs.Find("UI_MENU_ENTRY_HELP")), 20, 100);
    SetPosition(defs.Data(defs.Find("UI_MENU_ENTRY_QUIT")), 25, 125);
}

}  // namespace

bool AddPages(std::vector<uint8_t>& file, bool pause, const char*& error) {
    try {
        Defs defs(file, pause ? "UI_LIST_PAUSE_MENU" : "UI_FRONTEND_OPTIONS_MENU");
        if (pause) Pause(defs);
        else Title(defs);
        file = defs.Write();
        return true;
    } catch (const Bad& e) {
        error = e.why;
        return false;
    }
}

}  // namespace fable_menu
