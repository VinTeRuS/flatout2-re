#include "bfs.h"

#include <zlib.h>

#include <algorithm>
#include <cstdio>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>

#include "guest.h"

namespace native {

namespace {

uint32_t U32(const uint8_t* p) { uint32_t v; memcpy(&v, p, 4); return v; }
uint16_t U16(const uint8_t* p) { uint16_t v; memcpy(&v, p, 2); return v; }

std::string Norm(const std::string& s) {
    std::string r = s;
    for (char& c : r) c = c == '\\' ? '/' : char(tolower((unsigned char)c));
    return r;
}

uint32_t NameHash(const std::string& s) {
    uint32_t n = uint32_t(s.size()), step = (n >> 5) + 1, h = n;
    for (uint32_t i = n; i >= step; i -= step) h ^= ((h << 5) + (h >> 2) + uint8_t(s[i - 1]));
    return h % 997;
}

struct Archive {
    std::string path;
    std::vector<uint8_t> h;
    uint32_t nb = 0, S = 0, bits = 0;
    const uint32_t* offs = nullptr;
    const uint16_t* lens = nullptr;
    const int16_t* tree = nullptr;
    bool ok = false;

    explicit Archive(const std::string& p) : path(p) {
        FILE* f = fopen(p.c_str(), "rb");
        if (!f) return;
        uint8_t hd[16];
        if (fread(hd, 1, 16, f) != 16 || memcmp(hd, "bfs1", 4) != 0) { fclose(f); return; }
        uint32_t hl = (U32(hd + 8) & 0x7fffffffu);
        hl = (hl + 3) & ~3u;
        h.resize(hl);
        fseek(f, 0, SEEK_SET);
        size_t got = fread(h.data(), 1, hl, f);
        fclose(f);
        if (got != hl || hl < 0x20) return;
        nb = U32(&h[0x10]);
        S = 0x14 + nb * 8;
        if (S + 20 > hl) return;
        uint32_t d[5];
        for (int i = 0; i < 5; ++i) d[i] = U32(&h[S + 4 * i]);
        uint32_t n = (d[2] - d[1]) / 4;
        if (S + d[4] > hl || S + d[2] + 2 * n > hl) return;
        offs = reinterpret_cast<const uint32_t*>(&h[S + d[1]]);
        lens = reinterpret_cast<const uint16_t*>(&h[S + d[2]]);
        tree = reinterpret_cast<const int16_t*>(&h[S + d[3]]);
        bits = S + d[4];
        nstr = n;
        ok = true;
    }
    uint32_t nstr = 0;

    std::string Str(uint32_t i) const {
        std::string out;
        if (i >= nstr) return out;
        uint64_t p = uint64_t(offs[i]) * 8;
        for (uint32_t k = 0; k < lens[i]; ++k) {
            int e = 0, a = tree[0];
            while (a >= 0) {
                if (bits + (p >> 3) >= h.size()) return out;
                int b = (h[bits + (p >> 3)] >> (p & 7)) & 1;
                ++p;
                e = b ? e + 1 : a;
                a = tree[e];
            }
            out.push_back(char(a & 0xff));
        }
        return out;
    }

    struct Ent { uint8_t flags; uint32_t off, usize, csize; };
    // Entries of one hash bucket (k < 997) whose normalised name matches.
    bool FindIn(uint32_t k, const std::string& want, Ent* e) const {
        uint32_t o = U32(&h[0x14 + k * 8]), c = U32(&h[0x14 + k * 8 + 4]);
        for (uint32_t i = 0; i < c; ++i) {
            if (o + 0x18 > h.size()) return false;
            const uint8_t* p = &h[o];
            uint8_t np = p[1];
            std::string name = Norm(Str(U16(p + 0x14)) + "/" + Str(U16(p + 0x16)));
            if (name == want) { *e = {p[0], U32(p + 4), U32(p + 8), U32(p + 12)}; return true; }
            o += 0x18 + 4 * np;
        }
        return false;
    }
    bool Find(const std::string& want, Ent* e) const {
        if (!ok) return false;
        if (FindIn(NameHash(want), want, e)) return true;
        for (uint32_t k = 0; k < std::min<uint32_t>(nb, 997); ++k)  // hash differs from ours: scan
            if (FindIn(k, want, e)) return true;
        return false;
    }
    bool Read(const Ent& e, std::vector<uint8_t>& out) const {
        FILE* f = fopen(path.c_str(), "rb");
        if (!f) return false;
        std::vector<uint8_t> raw(e.csize);
        fseek(f, e.off, SEEK_SET);
        bool good = fread(raw.data(), 1, e.csize, f) == e.csize;
        fclose(f);
        if (!good) return false;
        if ((e.flags & 1) && e.csize != e.usize) {
            out.resize(e.usize);
            uLongf n = e.usize;
            return uncompress(out.data(), &n, raw.data(), e.csize) == Z_OK && n == e.usize;
        }
        out = std::move(raw);
        return true;
    }
};

std::vector<std::string> ListFile(const std::string& dir, const char* name) {
    std::vector<std::string> r;
    FILE* f = fopen((dir + "/" + name).c_str(), "rb");
    if (!f) {
        // case-insensitive: the real name on a case-sensitive file system
        return r;
    }
    char line[512];
    while (fgets(line, sizeof line, f)) {
        std::string s = line;
        while (!s.empty() && isspace((unsigned char)s.back())) s.pop_back();
        if (!s.empty()) r.push_back(s);
    }
    fclose(f);
    return r;
}

}  // namespace

bool BfsReadFrom(const std::string& archive, const char* path, std::vector<uint8_t>& out) {
    Archive a(archive);
    Archive::Ent e;
    return a.Find(Norm(path), &e) && a.Read(e, out);
}

bool BfsRead(const char* path, std::vector<uint8_t>& out) {
    static std::mutex mu;
    static std::vector<std::unique_ptr<Archive>> archives;
    static bool loaded = false;
    std::lock_guard<std::mutex> l(mu);
    if (!loaded) {
        loaded = true;
        std::string dir = g_game_dir ? g_game_dir : ".";
        for (const char* list : {"filesystem", "patch"})
            for (const std::string& n : ListFile(dir, list)) {
                auto a = std::make_unique<Archive>(dir + "/" + n);
                if (a->ok) archives.push_back(std::move(a));
            }
    }
    std::string want = Norm(path);
    for (size_t i = archives.size(); i-- > 0;) {
        Archive::Ent e;
        if (archives[i]->Find(want, &e)) return archives[i]->Read(e, out);
    }
    return false;
}

// ---- writer (port of tools/bfs.py pack) ----
namespace {
std::vector<int> Fix(int lo, int hi, int base) {
    if (hi - lo == 1) return {lo - 256};
    int m = (lo + hi) / 2;
    std::vector<int> one = Fix(m, hi, base + 1);
    int zbase = base + 1 + int(one.size());
    std::vector<int> r{zbase};
    r.insert(r.end(), one.begin(), one.end());
    std::vector<int> z = Fix(lo, m, zbase);
    r.insert(r.end(), z.begin(), z.end());
    return r;
}
template <typename T>
void Put(std::vector<uint8_t>& b, size_t at, T v) { memcpy(&b[at], &v, sizeof v); }
}  // namespace

bool BfsWrite(const std::string& out_path, const std::vector<std::pair<std::string, std::string>>& files) {
    struct Rec { std::string name; const std::string* data; uint32_t d, n; };
    std::vector<std::string> strs;
    std::map<std::string, uint32_t> sid;
    auto sidx = [&](const std::string& t) {
        auto it = sid.find(t);
        if (it != sid.end()) return it->second;
        sid[t] = uint32_t(strs.size());
        strs.push_back(t);
        return sid[t];
    };
    std::vector<int> tree = Fix(0, 256, 0);
    std::vector<Rec> recs;
    for (auto& f : files) {
        std::string name = Norm(f.first);
        size_t s = name.rfind('/');
        if (s == std::string::npos) return false;
        recs.push_back({name, &f.second, sidx(name.substr(0, s)), sidx(name.substr(s + 1))});
    }
    std::vector<uint8_t> bits;
    std::vector<uint32_t> offs;
    for (auto& t : strs) {
        offs.push_back(uint32_t(bits.size()));
        int acc = 0, nb = 0;
        for (unsigned char ch : t) {
            int lo = 0, hi = 256;
            while (hi - lo > 1) {
                int m = (lo + hi) / 2, b;
                if (ch >= m) { b = 1; lo = m; } else { b = 0; hi = m; }
                acc |= b << nb;
                if (++nb == 8) { bits.push_back(uint8_t(acc)); acc = 0; nb = 0; }
            }
        }
        if (nb) bits.push_back(uint8_t(acc));
    }
    bits.insert(bits.end(), 4, 0);
    std::vector<std::vector<const Rec*>> buckets(997);
    for (auto& r : recs) buckets[NameHash(r.name)].push_back(&r);
    uint32_t S = 0x14 + 997 * 8;
    uint32_t ns = uint32_t(strs.size());
    uint32_t o_offs = 0x14, o_lens = o_offs + 4 * ns, o_tree = (o_lens + 2 * ns + 3) & ~3u;
    uint32_t o_bits = o_tree + 2 * uint32_t(tree.size()), o_ents = (o_bits + uint32_t(bits.size()) + 3) & ~3u;
    uint32_t hdr_len = S + o_ents + 0x18 * uint32_t(recs.size());
    uint32_t data_off = (hdr_len + 15) & ~15u;
    std::map<std::string, uint32_t> offmap;
    uint32_t pos = data_off;
    for (auto& r : recs) { offmap[r.name] = pos; pos += uint32_t(r.data->size()); }
    std::vector<uint8_t> h(data_off, 0);
    Put<uint32_t>(h, 0, 0x31736662); Put<uint32_t>(h, 4, 0x20040505); Put<uint32_t>(h, 8, hdr_len);
    Put<uint32_t>(h, 12, uint32_t(recs.size())); Put<uint32_t>(h, 16, 997); Put<uint32_t>(h, 20 - 4 + 4, 0);
    // python packs '<6I' at 0 but the bucket table starts at 0x14 (the 6th word is overwritten by bucket 0)
    uint32_t e = S + o_ents;
    for (uint32_t k = 0; k < 997; ++k) {
        Put<uint32_t>(h, 0x14 + 8 * k, buckets[k].empty() ? 0 : e);
        Put<uint32_t>(h, 0x14 + 8 * k + 4, uint32_t(buckets[k].size()));
        for (const Rec* r : buckets[k]) {
            uint32_t sz = uint32_t(r->data->size());
            h[e] = 4; h[e + 1] = 0;
            Put<uint32_t>(h, e + 4, offmap[r->name]); Put<uint32_t>(h, e + 8, sz); Put<uint32_t>(h, e + 12, sz);
            Put<uint32_t>(h, e + 16, 0); Put<uint16_t>(h, e + 20, uint16_t(r->d)); Put<uint16_t>(h, e + 22, uint16_t(r->n));
            e += 0x18;
        }
    }
    Put<uint32_t>(h, S, o_ents); Put<uint32_t>(h, S + 4, o_offs); Put<uint32_t>(h, S + 8, o_lens);
    Put<uint32_t>(h, S + 12, o_tree); Put<uint32_t>(h, S + 16, o_bits);
    for (uint32_t i = 0; i < ns; ++i) { Put<uint32_t>(h, S + o_offs + 4 * i, offs[i]); Put<uint16_t>(h, S + o_lens + 2 * i, uint16_t(strs[i].size())); }
    for (size_t i = 0; i < tree.size(); ++i) Put<int16_t>(h, S + o_tree + 2 * i, int16_t(tree[i]));
    memcpy(&h[S + o_bits], bits.data(), bits.size());
    std::string tmp = out_path + ".tmp";
    FILE* f = fopen(tmp.c_str(), "wb");
    if (!f) return false;
    bool ok = fwrite(h.data(), 1, h.size(), f) == h.size();
    for (auto& r : recs) ok = ok && fwrite(r.data->data(), 1, r.data->size(), f) == r.data->size();
    ok = (fclose(f) == 0) && ok;
    if (!ok) { remove(tmp.c_str()); return false; }
    return rename(tmp.c_str(), out_path.c_str()) == 0;
}

}  // namespace native
