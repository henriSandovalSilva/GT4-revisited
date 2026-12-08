#include "gt4r/formats/course/gltf_course.h"

#include "gt4r/formats/course/runway_gtrw.h"

#include "base/file.h"
#include "base/log.h"
#include "formats/json.h"
#include "formats/ktx2.h"
#include "formats/png_reader.h"
#include "formats/texture_pack.h"

#include <algorithm>
#include <atomic>
#include <cctype>
#include <cmath>
#include <compare>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <map>
#include <memory>
#include <numeric>
#include <optional>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace gt4r::course {

namespace {

using gt3r::json::Value;
namespace scene = gt3r::scene;

constexpr float kPi = 3.14159265358979323846f;
constexpr float kScenerySectorSize = 180.0f;
constexpr u32 kMaxCourseTextureDim = 4096;

void put32(Bytes& b, size_t o, u32 v) {
    if (o + 4 <= b.size())
        for (size_t i = 0; i < 4; ++i) b[o + i] = u8(v >> (8 * i));
}

void putf(Bytes& b, size_t o, float v) {
    if (o + 4 <= b.size()) std::memcpy(b.data() + o, &v, 4);
}

void putf3(Bytes& b, size_t o, const std::array<float, 3>& v) {
    putf(b, o, v[0]), putf(b, o + 4, v[1]), putf(b, o + 8, v[2]);
}

std::string upper(std::string_view s) {
    std::string out(s);
    for (char& c : out) c = char(std::toupper(static_cast<unsigned char>(c)));
    return out;
}

bool starts_with(std::string_view s, std::string_view prefix) {
    return s.size() >= prefix.size() && s.compare(0, prefix.size(), prefix) == 0;
}

bool is_road_overlay_name(std::string_view uname) {
    static constexpr std::string_view kPatterns[] = {
        "ROADLINE", "RDLN", "ROADGRID", "STARTGRID", "GRIDBOX", "GRIDLINE",
        "SKID", "GROOVE", "DECAL", "STARTLINE", "FINISHLINE", "PITLINE", "PAINTLINE", "MARKING",
    };
    for (std::string_view pat : kPatterns)
        if (uname.find(pat) != std::string_view::npos) return true;
    return false;
}

int parse_trailing_index(std::string_view name, std::string_view prefix) {
    if (name.size() <= prefix.size()) return 0;
    const std::string_view tail = name.substr(prefix.size());
    int val = 0;
    bool any = false;
    for (char c : tail) {
        if (c >= '0' && c <= '9') {
            val = val * 10 + (c - '0');
            any = true;
        } else if (any) {
            break;
        }
    }
    return any ? val : 0;
}

bool is_finite(const Vec3& p) {
    return std::isfinite(p.x) && std::isfinite(p.y) && std::isfinite(p.z);
}

u32 rgba8(float r, float g, float b, float a) {
    auto c = [](float v) { return u32(std::lround(std::clamp(v, 0.0f, 1.0f) * 255.0f)); };
    return c(r) | (c(g) << 8) | (c(b) << 16) | (c(a) << 24);
}

struct Mat4 {
    float m[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1}; // column-major

    Mat4 operator*(const Mat4& b) const {
        Mat4 r;
        for (int c = 0; c < 4; ++c)
            for (int rr = 0; rr < 4; ++rr) {
                float s = 0;
                for (int k = 0; k < 4; ++k) s += m[k * 4 + rr] * b.m[c * 4 + k];
                r.m[c * 4 + rr] = s;
            }
        return r;
    }
    void point(const float* p, float* out) const {
        for (int r = 0; r < 3; ++r) out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2] + m[12 + r];
    }
    void dir(const float* p, float* out) const {
        for (int r = 0; r < 3; ++r) out[r] = m[r] * p[0] + m[4 + r] * p[1] + m[8 + r] * p[2];
    }
    Vec3 translation() const { return {m[12], m[13], m[14]}; }
};

Mat4 node_matrix(const Value& n) {
    Mat4 out;
    if (n.has("matrix") && n["matrix"].size() == 16) {
        for (int i = 0; i < 16; ++i) out.m[i] = float(n["matrix"][size_t(i)].number());
        return out;
    }
    float t[3] = {0, 0, 0}, s[3] = {1, 1, 1}, q[4] = {0, 0, 0, 1};
    for (int i = 0; i < 3; ++i) {
        if (n["translation"].size() == 3) t[i] = float(n["translation"][size_t(i)].number());
        if (n["scale"].size() == 3) s[i] = float(n["scale"][size_t(i)].number());
    }
    if (n["rotation"].size() == 4)
        for (int i = 0; i < 4; ++i) q[i] = float(n["rotation"][size_t(i)].number());
    const float x = q[0], y = q[1], z = q[2], w = q[3];
    const float r[9] = {1 - 2 * (y * y + z * z), 2 * (x * y + z * w),     2 * (x * z - y * w),
                        2 * (x * y - z * w),     1 - 2 * (x * x + z * z), 2 * (y * z + x * w),
                        2 * (x * z + y * w),     2 * (y * z - x * w),     1 - 2 * (x * x + y * y)};
    for (int c = 0; c < 3; ++c)
        for (int rr = 0; rr < 3; ++rr) out.m[c * 4 + rr] = r[c * 3 + rr] * s[c];
    out.m[12] = t[0], out.m[13] = t[1], out.m[14] = t[2];
    return out;
}

struct Glb {
    Value doc;
    ByteSpan bin;

    struct Accessor {
        const u8* base = nullptr;
        size_t count = 0, stride = 0, comps = 0;
        int ctype = 0;
        bool normalized = false;

        float get(size_t i, size_t c) const {
            if (!base || i >= count || c >= comps) return 0.0f;
            const u8* p = base + i * stride;
            switch (ctype) {
            case 5126: { float f; std::memcpy(&f, p + c * 4, 4); return f; }
            case 5125: { u32 v; std::memcpy(&v, p + c * 4, 4); return float(v); }
            case 5123: { u16 v; std::memcpy(&v, p + c * 2, 2); return normalized ? v / 65535.0f : float(v); }
            case 5121: { u8 v = p[c]; return normalized ? v / 255.0f : float(v); }
            case 5122: { s16 v; std::memcpy(&v, p + c * 2, 2); return normalized ? std::max(v / 32767.0f, -1.0f) : float(v); }
            case 5120: { gt3r::s8 v = gt3r::s8(p[c]); return normalized ? std::max(v / 127.0f, -1.0f) : float(v); }
            }
            return 0;
        }
        u32 index(size_t i) const { return u32(get(i, 0)); }
    };

    static size_t size_of(const Value& v, size_t max, const char* what) {
        const double d = v.number();
        if (!std::isfinite(d) || d < 0 || d > double(max) || d != std::floor(d))
            throw FormatError(std::string("glTF course: bad ") + what);
        return size_t(d);
    }

    ByteSpan view(int v) const {
        if (v < 0) throw FormatError("glTF course: missing buffer view");
        const Value& bv = doc["bufferViews"][size_t(v)];
        if (!bv.is_object()) throw FormatError("glTF course: missing buffer view");
        if (bv["buffer"].integer() != 0) throw FormatError("glTF course: only embedded GLB binary buffer is supported");
        const size_t off = size_of(bv["byteOffset"], bin.size(), "buffer view offset");
        const size_t len = size_of(bv["byteLength"], bin.size() - off, "buffer view length");
        return bin.subspan(off, len);
    }

    Accessor accessor(int a) const {
        if (a < 0) throw FormatError("glTF course: missing accessor");
        const Value& ac = doc["accessors"][size_t(a)];
        if (!ac.is_object()) throw FormatError("glTF course: missing accessor");
        if (ac.has("sparse")) throw FormatError("glTF course: sparse accessors are not supported");
        static const std::map<std::string, size_t> kComps = {{"SCALAR", 1}, {"VEC2", 2}, {"VEC3", 3}, {"VEC4", 4}};
        Accessor r;
        const auto it = kComps.find(ac["type"].string());
        if (it == kComps.end()) throw FormatError("glTF course: unsupported accessor type " + ac["type"].string());
        r.comps = it->second;
        r.ctype = ac["componentType"].integer();
        r.normalized = ac["normalized"].boolean();
        const size_t csize = r.ctype == 5126 || r.ctype == 5125 ? 4 : r.ctype == 5123 || r.ctype == 5122 ? 2 : 1;
        const ByteSpan v = view(ac["bufferView"].integer());
        r.count = size_of(ac["count"], v.size(), "accessor count");
        const size_t stride = size_of(doc["bufferViews"][size_t(ac["bufferView"].integer())]["byteStride"], 252, "byte stride");
        r.stride = stride ? stride : csize * r.comps;
        const size_t off = size_of(ac["byteOffset"], v.size(), "accessor offset");
        if (r.count && (u64(r.count) - 1) * r.stride + csize * r.comps > u64(v.size() - off))
            throw FormatError("glTF course: accessor out of range");
        r.base = v.data() + off;
        return r;
    }
};

Glb parse_glb(ByteSpan file) {
    if (file.size() < 20 || !gt3r::has_magic(file, "glTF")) throw FormatError("glTF course: not a GLB file");
    if (rd32(file, 4) != 2) throw FormatError("glTF course: only glTF 2.0 is supported");
    const u32 total = rd32(file, 8);
    if (total > file.size()) throw FormatError("glTF course: truncated GLB");
    Glb g;
    size_t pos = 12;
    bool has_json = false;
    while (pos + 8 <= total) {
        const u32 clen = rd32(file, pos), ctype = rd32(file, pos + 4);
        pos += 8;
        if (clen > total - pos) throw FormatError("glTF course: truncated chunk");
        if (ctype == 0x4E4F534Au && !has_json) { // "JSON"
            g.doc = gt3r::json::Value::parse(std::string_view(reinterpret_cast<const char*>(file.data() + pos), clen));
            has_json = true;
        } else if (ctype == 0x004E4942u) { // "BIN\0"
            g.bin = file.subspan(pos, clen);
        }
        pos += clen;
    }
    if (!has_json || !g.doc.is_object()) throw FormatError("glTF course: missing JSON chunk");
    return g;
}

// Surface classification from COL_* node name: returns {bits (material), kind (flags)}.
// GT4 RNW4 materials: 0 asphalt, 1 concrete, 2 dirt, 3 gravel/sand, 4 grass, 5 snow, 10 curb.
// GT4 RNW4 kind flags: bit 0 = pit lane, bit 1 = wet.
std::pair<u8, u8> classify_col_surface(std::string_view upper_name) {
    u8 bits = 0, kind = 0;
    std::string_view rest = upper_name.substr(4); // strip "COL_"
    if (starts_with(rest, "WET_")) {
        kind |= 2;
        rest = rest.substr(4);
    }
    if (starts_with(rest, "PIT")) {
        kind |= 1;
        bits = 0;
    } else if (starts_with(rest, "ASPHALT") || starts_with(rest, "TARMAC")) {
        bits = 0;
    } else if (starts_with(rest, "CONCRETE") || starts_with(rest, "ROAD")) {
        bits = 1;
    } else if (starts_with(rest, "DIRT")) {
        bits = 2;
    } else if (starts_with(rest, "GRAVEL") || starts_with(rest, "SAND")) {
        bits = 3;
    } else if (starts_with(rest, "GRASS")) {
        bits = 4;
    } else if (starts_with(rest, "SNOW") || starts_with(rest, "ICE")) {
        bits = 5;
    } else if (starts_with(rest, "CURB") || starts_with(rest, "KERB")) {
        bits = 10;
    }
    return {bits, kind};
}

struct RawColTriangle {
    std::array<Vec3, 3> v{}; // oriented with +Y normal: (b - a) x (c - a)
    u8 bits = 0;
    u8 kind = 0;
};

int col_surface_priority(u8 bits, u8 kind) {
    if (kind & 1) return 0; // COL_PIT (pit lane)
    switch (bits) {
    case 10: return 1; // COL_CURB / COL_KERB
    case 0:  return 2; // COL_ASPHALT / COL_TARMAC
    case 1:  return 3; // COL_CONCRETE / COL_ROAD
    case 2:  return 4; // COL_DIRT
    case 3:  return 5; // COL_GRAVEL / COL_SAND
    case 5:  return 6; // COL_SNOW / COL_ICE
    case 4:  return 7; // COL_GRASS
    default: return 8;
    }
}

bool is_paved_col_surface(u8 bits, u8 kind) {
    return (kind & 1) != 0 || bits == 0 || bits == 1 || bits == 10;
}

bool is_soft_offtrack_col_surface(u8 bits, u8 kind) {
    return !is_paved_col_surface(bits, kind) && (bits == 2 || bits == 3 || bits == 4 || bits == 5);
}

bool orient_walkable_triangle(const Vec3& a, const Vec3& b, const Vec3& c, std::array<Vec3, 3>& out_v) {
    if (!is_finite(a) || !is_finite(b) || !is_finite(c)) return false;
    const float ux = b.x - a.x, uy = b.y - a.y, uz = b.z - a.z;
    const float vx = c.x - a.x, vy = c.y - a.y, vz = c.z - a.z;
    const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
    const float nl = std::sqrt(nx * nx + ny * ny + nz * nz);
    if (!std::isfinite(nl) || nl < 1e-6f || std::fabs(ny / nl) < 0.05f) return false;
    // GT4 RNW4 requires (b - a) x (c - a) pointing +Y.
    if (ny >= 0.0f) out_v = {a, b, c};
    else out_v = {a, c, b};
    return true;
}

float normalize_zero(float f) {
    return f == 0.0f ? 0.0f : f; // canonicalize -0.0f to +0.0f
}

u32 float_bits(float f) {
    u32 b = 0;
    std::memcpy(&b, &f, sizeof(u32));
    return b;
}

Vec3 canonicalize_vec3(const Vec3& p) {
    return {normalize_zero(p.x), normalize_zero(p.y), normalize_zero(p.z)};
}

Vec3 bary_mix(const std::array<Vec3, 3>& v, float w0, float w1, float w2) {
    return {v[0].x * w0 + v[1].x * w1 + v[2].x * w2,
            v[0].y * w0 + v[1].y * w1 + v[2].y * w2,
            v[0].z * w0 + v[1].z * w1 + v[2].z * w2};
}

struct PavedHit {
    float y = 0.0f;
    bool strict_interior = false;
};

struct PavedSurfaceGrid {
    struct Entry {
        size_t tri_idx = 0;
        float x0 = 0, x1 = 0, z0 = 0, z1 = 0;
        float y0 = 0, y1 = 0;
    };

    const std::vector<RawColTriangle>* tris = nullptr;
    std::vector<Entry> entries;
    std::vector<u32> cell_start;
    std::vector<u32> cell_list;
    float min_x = 0, max_x = 0, min_z = 0, max_z = 0;
    float gx0 = 0, gz0 = 0, cell = 0;
    int nx = 0, nz = 0;

    int to_cx(float x) const { return std::clamp(int((x - gx0) / cell), 0, nx - 1); }
    int to_cz(float z) const { return std::clamp(int((z - gz0) / cell), 0, nz - 1); }
    bool valid() const { return !entries.empty() && nx > 0 && nz > 0; }

    static PavedSurfaceGrid build(const std::vector<RawColTriangle>& all_tris, const std::vector<size_t>& paved_idx) {
        PavedSurfaceGrid g;
        g.tris = &all_tris;
        if (paved_idx.empty()) return g;

        g.min_x = g.min_z = 1e30f;
        g.max_x = g.max_z = -1e30f;
        g.entries.reserve(paved_idx.size());
        for (size_t ti : paved_idx) {
            const auto& v = all_tris[ti].v;
            Entry e;
            e.tri_idx = ti;
            e.x0 = std::min({v[0].x, v[1].x, v[2].x});
            e.x1 = std::max({v[0].x, v[1].x, v[2].x});
            e.z0 = std::min({v[0].z, v[1].z, v[2].z});
            e.z1 = std::max({v[0].z, v[1].z, v[2].z});
            e.y0 = std::min({v[0].y, v[1].y, v[2].y});
            e.y1 = std::max({v[0].y, v[1].y, v[2].y});
            g.min_x = std::min(g.min_x, e.x0), g.max_x = std::max(g.max_x, e.x1);
            g.min_z = std::min(g.min_z, e.z0), g.max_z = std::max(g.max_z, e.z1);
            g.entries.push_back(e);
        }

        g.gx0 = g.min_x - 1.0f;
        g.gz0 = g.min_z - 1.0f;
        g.cell = std::max({4.0f, (g.max_x - g.min_x + 2.0f) / 256.0f, (g.max_z - g.min_z + 2.0f) / 256.0f});
        if (!std::isfinite(g.cell) || g.cell <= 0.0f) {
            g.entries.clear();
            return g;
        }
        g.nx = std::max(1, int((g.max_x - g.gx0 + 1.0f) / g.cell) + 1);
        g.nz = std::max(1, int((g.max_z - g.gz0 + 1.0f) / g.cell) + 1);

        auto entry_range = [&](const Entry& e, int& x0, int& x1, int& z0, int& z1) {
            const float room = 0.01f + 1e-3f * std::max(e.x1 - e.x0, e.z1 - e.z0);
            x0 = g.to_cx(e.x0 - room), x1 = g.to_cx(e.x1 + room);
            z0 = g.to_cz(e.z0 - room), z1 = g.to_cz(e.z1 + room);
        };

        g.cell_start.assign(size_t(g.nx) * size_t(g.nz) + 1, 0);
        for (const Entry& e : g.entries) {
            int x0, x1, z0, z1;
            entry_range(e, x0, x1, z0, z1);
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x) ++g.cell_start[size_t(z) * size_t(g.nx) + size_t(x) + 1];
        }
        for (size_t k = 1; k < g.cell_start.size(); ++k) g.cell_start[k] += g.cell_start[k - 1];
        g.cell_list.resize(g.cell_start.back());
        std::vector<u32> fill(g.cell_start.begin(), g.cell_start.end() - 1);
        for (u32 ei = 0; ei < g.entries.size(); ++ei) {
            int x0, x1, z0, z1;
            entry_range(g.entries[ei], x0, x1, z0, z1);
            for (int z = z0; z <= z1; ++z)
                for (int x = x0; x <= x1; ++x) g.cell_list[fill[size_t(z) * size_t(g.nx) + size_t(x)]++] = ei;
        }
        return g;
    }

    bool overlaps_any_cell(const std::array<Vec3, 3>& v) const {
        const float tx0 = std::min({v[0].x, v[1].x, v[2].x});
        const float tx1 = std::max({v[0].x, v[1].x, v[2].x});
        const float tz0 = std::min({v[0].z, v[1].z, v[2].z});
        const float tz1 = std::max({v[0].z, v[1].z, v[2].z});
        if (tx1 < min_x - 0.05f || tx0 > max_x + 0.05f || tz1 < min_z - 0.05f || tz0 > max_z + 0.05f) return false;
        const int cx0 = to_cx(tx0 - 0.05f), cx1 = to_cx(tx1 + 0.05f);
        const int cz0 = to_cz(tz0 - 0.05f), cz1 = to_cz(tz1 + 0.05f);
        for (int cz = cz0; cz <= cz1; ++cz)
            for (int cx = cx0; cx <= cx1; ++cx) {
                const size_t ci = size_t(cz) * size_t(nx) + size_t(cx);
                if (cell_start[ci] != cell_start[ci + 1]) return true;
            }
        return false;
    }

    // Highest paved triangle at (p.x, p.z) with (p.y - h) in [-max_below, +max_above].
    std::optional<PavedHit> query_near(const Vec3& p, float max_below, float max_above) const {
        if (p.x < min_x - 0.05f || p.x > max_x + 0.05f || p.z < min_z - 0.05f || p.z > max_z + 0.05f)
            return std::nullopt;
        const size_t ci = size_t(to_cz(p.z)) * size_t(nx) + size_t(to_cx(p.x));
        const u32 beg = cell_start[ci], end = cell_start[ci + 1];
        if (beg == end) return std::nullopt;

        std::optional<PavedHit> best;
        for (u32 idx = beg; idx < end; ++idx) {
            const Entry& e = entries[cell_list[idx]];
            const float room = 0.01f + 1e-3f * std::max(e.x1 - e.x0, e.z1 - e.z0);
            if (p.x < e.x0 - room || p.x > e.x1 + room || p.z < e.z0 - room || p.z > e.z1 + room) continue;
            if (p.y < e.y0 - max_below - 0.01f || p.y > e.y1 + max_above + 0.01f) continue;

            const auto& v = (*tris)[e.tri_idx].v;
            const Vec3 &a = v[0], &b = v[1], &c = v[2];
            const float det = (b.z - c.z) * (a.x - c.x) + (c.x - b.x) * (a.z - c.z);
            if (std::fabs(det) < 1e-9f) continue;
            const float inv_det = 1.0f / det;
            const float u = ((b.z - c.z) * (p.x - c.x) + (c.x - b.x) * (p.z - c.z)) * inv_det;
            const float vv = ((c.z - a.z) * (p.x - c.x) + (a.x - c.x) * (p.z - c.z)) * inv_det;
            const float w = 1.0f - u - vv;
            if (u < -1e-4f || vv < -1e-4f || w < -1e-4f) continue;

            const float h = u * a.y + vv * b.y + w * c.y;
            const float dy = p.y - h;
            if (dy < -max_below || dy > max_above) continue;

            const bool strict = (u > 1e-3f && vv > 1e-3f && w > 1e-3f);
            if (!best || h > best->y) {
                best = PavedHit{h, strict};
            } else if (strict && std::fabs(h - best->y) <= 1e-4f) {
                best->strict_interior = true;
            }
        }
        return best;
    }
};

struct OfftrackCleanupStats {
    size_t sunk = 0;
    size_t dropped = 0;
};

enum class OfftrackAction { Keep, Sunk, Drop };

OfftrackAction sanitize_offtrack_triangle(const PavedSurfaceGrid& grid, RawColTriangle& t) {
    constexpr float kCoplanarEps = 0.002f;      // 2 mm nearly-coplanar / float rounding band
    constexpr float kMaxIntrudeAbove = 0.75f;   // 75 cm ceiling stays well below real bridges/tunnels
    constexpr float kFullyCoveredBelow = 0.25f; // 25 cm depth for redundant sheets tucked under road
    constexpr float kMaxSinkExcess = 0.08f;     // sink gentle overlaps; drop higher spanning chords
    constexpr float kSinkMargin = 0.015f;       // 1.5 cm clearance below paved surface

    static constexpr std::array<std::array<float, 3>, 4> kInteriorWeights = {{
        {1.0f / 3.0f, 1.0f / 3.0f, 1.0f / 3.0f},
        {4.0f / 6.0f, 1.0f / 6.0f, 1.0f / 6.0f},
        {1.0f / 6.0f, 4.0f / 6.0f, 1.0f / 6.0f},
        {1.0f / 6.0f, 1.0f / 6.0f, 4.0f / 6.0f},
    }};

    if (!grid.overlaps_any_cell(t.v)) return OfftrackAction::Keep;

    bool all_covered = true;
    for (int k = 0; k < 3 && all_covered; ++k) {
        if (!grid.query_near(t.v[k], kFullyCoveredBelow, kMaxIntrudeAbove)) all_covered = false;
    }
    for (const auto& w : kInteriorWeights) {
        if (!all_covered) break;
        if (!grid.query_near(bary_mix(t.v, w[0], w[1], w[2]), kFullyCoveredBelow, kMaxIntrudeAbove))
            all_covered = false;
    }
    if (all_covered) return OfftrackAction::Drop;

    bool any_interior_intrudes = false;
    for (const auto& w : kInteriorWeights) {
        if (grid.query_near(bary_mix(t.v, w[0], w[1], w[2]), kCoplanarEps, kMaxIntrudeAbove)) {
            any_interior_intrudes = true;
            break;
        }
    }

    // Clamp vertices intruding above paved surfaces without disturbing clean shared border seams.
    bool modified = false;
    std::array<Vec3, 3> adj = t.v;
    for (int k = 0; k < 3; ++k) {
        const std::optional<PavedHit> hit = grid.query_near(adj[k], kCoplanarEps, kMaxIntrudeAbove);
        if (!hit) continue;
        if (adj[k].y - hit->y > kCoplanarEps || hit->strict_interior || any_interior_intrudes) {
            adj[k].y = std::min(adj[k].y, hit->y - kSinkMargin);
            modified = true;
        }
    }
    if (modified) {
        std::array<Vec3, 3> oriented{};
        if (!orient_walkable_triangle(adj[0], adj[1], adj[2], oriented)) return OfftrackAction::Drop;
        t.v = oriented;
    }

    bool intrudes = false;
    float max_excess = 0.0f;
    for (const auto& w : kInteriorWeights) {
        const Vec3 p = bary_mix(t.v, w[0], w[1], w[2]);
        if (const std::optional<PavedHit> hit = grid.query_near(p, kCoplanarEps, kMaxIntrudeAbove)) {
            intrudes = true;
            max_excess = std::max(max_excess, p.y - hit->y);
        }
    }
    for (int e = 0; e < 3; ++e) {
        const Vec3& a = t.v[size_t(e)];
        const Vec3& b = t.v[size_t((e + 1) % 3)];
        const float elen = std::hypot(b.x - a.x, b.z - a.z);
        const int steps = elen > 12.0f ? std::min(16, int(std::ceil(elen / 4.0f))) : 4;
        for (int s = 1; s < steps; ++s) {
            const float frac = float(s) / float(steps);
            const Vec3 p{a.x + (b.x - a.x) * frac, a.y + (b.y - a.y) * frac, a.z + (b.z - a.z) * frac};
            if (const std::optional<PavedHit> hit = grid.query_near(p, kCoplanarEps, kMaxIntrudeAbove)) {
                const float ex = p.y - hit->y;
                if (ex > kCoplanarEps || hit->strict_interior) {
                    intrudes = true;
                    max_excess = std::max(max_excess, ex);
                }
            }
        }
    }

    if (intrudes) {
        if (max_excess > kMaxSinkExcess) return OfftrackAction::Drop;
        const float sink = std::max(0.0f, max_excess) + kSinkMargin;
        for (Vec3& v : t.v) v.y -= sink;
        modified = true;
    }
    return modified ? OfftrackAction::Sunk : OfftrackAction::Keep;
}

// Prevents nearly-coplanar off-track triangles (grass/gravel/dirt/snow) from winning
// downward raycasts over paved track surfaces (asphalt/pit/curb/concrete) while preserving
// clean seam edges, off-track runoffs, and multi-level bridges/tunnels.
OfftrackCleanupStats resolve_offtrack_overlaps(std::vector<RawColTriangle>& tris) {
    OfftrackCleanupStats stats;
    std::vector<size_t> paved_idx;
    paved_idx.reserve(tris.size());
    bool any_soft = false;
    for (size_t i = 0; i < tris.size(); ++i) {
        if (is_paved_col_surface(tris[i].bits, tris[i].kind)) paved_idx.push_back(i);
        else if (is_soft_offtrack_col_surface(tris[i].bits, tris[i].kind)) any_soft = true;
    }
    if (paved_idx.empty() || !any_soft) return stats;

    const PavedSurfaceGrid grid = PavedSurfaceGrid::build(tris, paved_idx);
    if (!grid.valid()) return stats;

    std::vector<u8> drop(tris.size(), 0);
    for (size_t ti = 0; ti < tris.size(); ++ti) {
        if (!is_soft_offtrack_col_surface(tris[ti].bits, tris[ti].kind)) continue;
        const OfftrackAction action = sanitize_offtrack_triangle(grid, tris[ti]);
        if (action == OfftrackAction::Drop) {
            drop[ti] = 1;
            ++stats.dropped;
        } else if (action == OfftrackAction::Sunk) {
            ++stats.sunk;
        }
    }

    if (stats.dropped > 0) {
        size_t dst = 0;
        for (size_t i = 0; i < tris.size(); ++i) {
            if (!drop[i]) {
                if (dst != i) tris[dst] = tris[i];
                ++dst;
            }
        }
        tris.resize(dst);
    }
    return stats;
}

void build_col_runway(std::vector<RawColTriangle>& raw_tris, Runway& road, const std::string& course_name) {
    road.vertices.clear();
    road.triangles.clear();
    if (raw_tris.empty()) return;

    const OfftrackCleanupStats cleanup = resolve_offtrack_overlaps(raw_tris);

    // Order paved track surfaces before off-track surfaces so exact coplanar ties in
    // RoadGround::test_cluster() and Runway::height_at() always resolve to the racing surface.
    std::stable_sort(raw_tris.begin(), raw_tris.end(), [](const RawColTriangle& a, const RawColTriangle& b) {
        return col_surface_priority(a.bits, a.kind) < col_surface_priority(b.bits, b.kind);
    });

    struct ColVertexKey {
        u32 bx = 0, by = 0, bz = 0;
        bool operator==(const ColVertexKey&) const = default;
    };
    struct ColVertexKeyHash {
        size_t operator()(const ColVertexKey& k) const noexcept {
            u64 h = (u64(k.bx) << 32) ^ u64(k.by);
            h ^= u64(k.bz) * 0x9e3779b97f4a7c15ULL;
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            h *= 0xc4ceb9fe1a85ec53ULL;
            h ^= h >> 33;
            return size_t(h);
        }
    };
    struct ColTriKey {
        u16 a = 0, b = 0, c = 0;
        bool operator==(const ColTriKey&) const = default;
    };
    struct ColTriKeyHash {
        size_t operator()(const ColTriKey& k) const noexcept {
            u64 h = (u64(k.a) << 32) | (u64(k.b) << 16) | u64(k.c);
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return size_t(h);
        }
    };

    const size_t est_tris = std::min<size_t>(raw_tris.size(), 0xFFFFu);
    road.triangles.reserve(est_tris);
    road.vertices.reserve(std::min<size_t>(est_tris, 0xFFFFu));

    std::unordered_map<ColVertexKey, u16, ColVertexKeyHash> vert_map;
    vert_map.reserve(est_tris);
    std::unordered_set<ColTriKey, ColTriKeyHash> seen_tris;
    seen_tris.reserve(est_tris);

    size_t dup_tris = 0;
    for (const RawColTriangle& rt : raw_tris) {
        Vec3 pos[3];
        ColVertexKey keys[3];
        for (int k = 0; k < 3; ++k) {
            pos[k] = canonicalize_vec3(rt.v[k]);
            keys[k] = {float_bits(pos[k].x), float_bits(pos[k].y), float_bits(pos[k].z)};
        }
        if (keys[0] == keys[1] || keys[1] == keys[2] || keys[2] == keys[0]) continue;

        u16 idx[3] = {0, 0, 0};
        bool found[3] = {false, false, false};
        size_t new_verts = 0;
        for (int k = 0; k < 3; ++k) {
            const auto it = vert_map.find(keys[k]);
            if (it != vert_map.end()) {
                idx[k] = it->second;
                found[k] = true;
            } else {
                ++new_verts;
            }
        }

        if (new_verts == 0) {
            std::array<u16, 3> sorted_v = {idx[0], idx[1], idx[2]};
            std::sort(sorted_v.begin(), sorted_v.end());
            if (seen_tris.find(ColTriKey{sorted_v[0], sorted_v[1], sorted_v[2]}) != seen_tris.end()) {
                ++dup_tris;
                continue;
            }
        }

        if (road.triangles.size() >= 0xFFFFu || road.vertices.size() + new_verts > 0xFFFFu) {
            throw FormatError("glTF course: collision mesh exceeds 65535 vertices/triangles (decimate COL_* meshes)");
        }

        for (int k = 0; k < 3; ++k) {
            if (!found[k]) {
                const u16 vi = u16(road.vertices.size());
                road.vertices.push_back({pos[k], -1, 255, 127});
                vert_map.emplace(keys[k], vi);
                idx[k] = vi;
            }
        }

        std::array<u16, 3> sorted_v = {idx[0], idx[1], idx[2]};
        std::sort(sorted_v.begin(), sorted_v.end());
        seen_tris.insert(ColTriKey{sorted_v[0], sorted_v[1], sorted_v[2]});

        Runway::Triangle tri;
        tri.v = {idx[0], idx[1], idx[2]};
        tri.bits = rt.bits;
        tri.kind = rt.kind;
        tri.flags = 0;
        road.triangles.push_back(tri);
    }

    if (cleanup.sunk > 0 || cleanup.dropped > 0 || dup_tris > 0) {
        LOG_INFO("glTF course %s: collision cleanup (%zu verts, %zu tris; sunk %zu / dropped %zu overlapping off-track tris, %zu duplicate tris)",
                 course_name.c_str(), road.vertices.size(), road.triangles.size(), cleanup.sunk, cleanup.dropped, dup_tris);
    }
}

// Extracts raw world-space triangles from a glTF mesh under `world`.
void extract_mesh_triangles(const Glb& g, int mesh_idx, const Mat4& world,
                            std::vector<std::array<Vec3, 3>>& out_tris) {
    const Value& mesh = g.doc["meshes"][size_t(mesh_idx)];
    if (!mesh.is_object()) return;
    const Value& prims = mesh["primitives"];
    for (size_t pi = 0; pi < prims.size(); ++pi) {
        const Value& pr = prims[pi];
        const int mode = pr.has("mode") ? pr["mode"].integer() : 4;
        if (mode != 4) continue; // TRIANGLES only
        const Value& attrs = pr["attributes"];
        if (!attrs.has("POSITION")) continue;
        const Glb::Accessor pos_acc = g.accessor(attrs["POSITION"].integer());
        std::vector<Vec3> verts(pos_acc.count);
        for (size_t i = 0; i < pos_acc.count; ++i) {
            const float lp[3] = {pos_acc.get(i, 0), pos_acc.get(i, 1), pos_acc.get(i, 2)};
            float wp[3];
            world.point(lp, wp);
            verts[i] = {wp[0], wp[1], wp[2]};
        }
        if (pr.has("indices")) {
            const Glb::Accessor idx_acc = g.accessor(pr["indices"].integer());
            for (size_t i = 0; i + 2 < idx_acc.count; i += 3) {
                const u32 a = idx_acc.index(i), b = idx_acc.index(i + 1), c = idx_acc.index(i + 2);
                if (a < verts.size() && b < verts.size() && c < verts.size()) out_tris.push_back({verts[a], verts[b], verts[c]});
            }
        } else {
            for (size_t i = 0; i + 2 < verts.size(); i += 3) out_tris.push_back({verts[i], verts[i + 1], verts[i + 2]});
        }
    }
}

// Builds a procedural atmospheric sky dome (horizon haze + seamless fBm clouds + subtle solar glow)
// when the .glb does not include a SKY_* mesh.
scene::Model make_procedural_sky(const db::ModCourseDef& def, const std::string& name) {
    scene::Model m;
    m.name = name + "/sky";

    // Deterministic 2D hash & smooth value noise for seamless sky-plane cloud layers.
    u32 name_hash = 2166136261u;
    for (unsigned char ch : name) {
        name_hash ^= u32(ch);
        name_hash *= 16777619u;
    }
    const float seed_x = float(name_hash & 0xFFu) * 0.137f;
    const float seed_z = float((name_hash >> 8) & 0xFFu) * 0.173f;

    auto hash2 = [](int ix, int iz) -> float {
        u32 h = u32(ix) * 374761393u + u32(iz) * 668265263u;
        h = (h ^ (h >> 13)) * 1274126177u;
        h ^= h >> 16;
        return float(h & 0x00FFFFFFu) * (1.0f / 16777216.0f);
    };
    auto vnoise = [&](float x, float z) -> float {
        const float fx = std::floor(x), fz = std::floor(z);
        const int ix = int(fx), iz = int(fz);
        const float tx = x - fx, tz = z - fz;
        const float ux = tx * tx * (3.0f - 2.0f * tx);
        const float uz = tz * tz * (3.0f - 2.0f * tz);
        const float a = hash2(ix, iz);
        const float b = hash2(ix + 1, iz);
        const float c = hash2(ix, iz + 1);
        const float d = hash2(ix + 1, iz + 1);
        return (a + (b - a) * ux) + ((c + (d - c) * ux) - (a + (b - a) * ux)) * uz;
    };
    auto fbm = [&](float x, float z, int octaves) -> float {
        float sum = 0.0f, amp = 0.5f, norm = 0.0f;
        for (int o = 0; o < octaves; ++o) {
            sum += amp * vnoise(x, z);
            norm += amp;
            // Rotate each octave slightly to eliminate axis-aligned grid artifacts.
            const float nx = x * 1.64f - z * 1.18f + 13.7f;
            const float nz = x * 1.18f + z * 1.64f + 7.3f;
            x = nx;
            z = nz;
            amp *= 0.5f;
        }
        return norm > 0.0f ? (sum / norm) : 0.0f;
    };
    auto smoothstep = [](float e0, float e1, float x) -> float {
        const float t = std::clamp((x - e0) / (e1 - e0), 0.0f, 1.0f);
        return t * t * (3.0f - 2.0f * t);
    };

    // Sun direction matches make_synthetic_env0() / SunParams::direction().
    const float sun_el = -def.sun_elevation * (kPi / 180.0f);
    const float sun_az = -def.sun_azimuth * (kPi / 180.0f);
    const float sun_dx = std::sin(sun_az) * std::cos(sun_el);
    const float sun_dy = -std::sin(sun_el);
    const float sun_dz = std::cos(sun_az) * std::cos(sun_el);

    // Compact 512x256 RGBA8 equirectangular dome texture (~512 KB VRAM).
    constexpr u32 kTexW = 512;
    constexpr u32 kTexH = 256;
    std::vector<u32> texels(size_t(kTexW) * size_t(kTexH));

    // Slightly deepen zenith relative to def.sky_color for natural Rayleigh falloff.
    const std::array<float, 3> zenith_col = def.night
        ? std::array<float, 3>{def.sky_color[0] * 0.55f, def.sky_color[1] * 0.58f, def.sky_color[2] * 0.72f}
        : std::array<float, 3>{def.sky_color[0] * 0.72f, def.sky_color[1] * 0.80f, std::min(1.0f, def.sky_color[2] * 0.96f)};

    for (u32 py = 0; py < kTexH; ++py) {
        // v = 0 -> zenith (+90 deg), v = 1 -> below horizon (-15 deg), matching dome rings.
        const float v = (float(py) + 0.5f) / float(kTexH);
        const float elev = (90.0f - 105.0f * v) * (kPi / 180.0f);
        const float sin_e = std::sin(elev);
        const float cos_e = std::cos(elev);

        for (u32 px = 0; px < kTexW; ++px) {
            const float u = (float(px) + 0.5f) / float(kTexW);
            const float az = 2.0f * kPi * u;
            const float dx = std::cos(az) * cos_e;
            const float dy = sin_e;
            const float dz = std::sin(az) * cos_e;

            const float sun_dot = std::clamp(dx * sun_dx + dy * sun_dy + dz * sun_dz, -1.0f, 1.0f);

            std::array<float, 3> col{};
            if (elev <= 0.0f) {
                const float g = std::clamp((elev * 180.0f / kPi + 15.0f) / 15.0f, 0.0f, 1.0f);
                const float gs = g * g * (3.0f - 2.0f * g);
                for (int k = 0; k < 3; ++k) col[k] = def.ground_color[k] * (1.0f - gs) + def.horizon_color[k] * gs;
            } else {
                const float e01 = std::clamp(elev / (0.5f * kPi), 0.0f, 1.0f);
                const float mid_t = std::pow(e01, 0.42f);
                const float zen_t = std::pow(e01, 1.15f);
                for (int k = 0; k < 3; ++k) {
                    const float base = def.horizon_color[k] * (1.0f - mid_t) + def.sky_color[k] * mid_t;
                    col[k] = base * (1.0f - zen_t) + zenith_col[k] * zen_t;
                }

                // Subtle atmospheric horizon haze band, warmer toward the sun quadrant.
                const float haze = std::exp(-elev * 11.0f) * (0.14f + 0.10f * std::max(sun_dot, 0.0f));
                for (int k = 0; k < 3; ++k) {
                    const float haze_c = def.night ? def.horizon_color[k] : (def.horizon_color[k] * 0.72f + def.sun_color[k] * 0.28f);
                    col[k] = col[k] * (1.0f - haze) + haze_c * haze;
                }

                // Solar glow: wide Mie scatter + tighter corona + soft disc core.
                if (!def.night && sun_dy > -0.05f) {
                    const float sd = std::max(sun_dot, 0.0f);
                    const float mie = std::pow(sd, 6.0f) * 0.16f;
                    const float corona = std::pow(sd, 48.0f) * 0.42f;
                    const float disc = smoothstep(0.9975f, 0.9995f, sun_dot) * 0.85f;
                    const float glow = mie + corona + disc;
                    for (int k = 0; k < 3; ++k) col[k] = std::min(1.0f, col[k] + def.sun_color[k] * glow);
                }

                // Seamless curved-plane cloud projection (zero azimuth seam, zero zenith pinching).
                if (dy > 0.012f) {
                    const float inv_h = 1.0f / (dy + 0.19f);
                    const float cx = dx * inv_h + seed_x;
                    const float cz = dz * inv_h + seed_z;
                    const float horiz_fade = smoothstep(0.015f, 0.18f, dy);

                    // Layer 1: high wispy cirrus streaks.
                    const float cirrus_n = fbm(cx * 0.45f + 4.2f, cz * 0.85f - 2.1f, 4);
                    const float cirrus = smoothstep(0.56f, 0.82f, cirrus_n) * 0.26f * horiz_fade;

                    // Layer 2: mid-altitude soft cumulus with light domain warp and sun-side shading.
                    const float wx = fbm(cx * 0.55f + 1.3f, cz * 0.55f + 2.7f, 3) - 0.5f;
                    const float wz = fbm(cx * 0.55f - 3.1f, cz * 0.55f + 5.4f, 3) - 0.5f;
                    const float c_raw = fbm(cx * 0.95f + wx * 0.65f, cz * 0.95f + wz * 0.65f, 5);
                    const float c_density = smoothstep(0.50f, 0.78f, c_raw) * horiz_fade;

                    // Approximate self-shadowing by sampling slightly toward the sun direction.
                    const float sx_off = sun_dx * 0.16f;
                    const float sz_off = sun_dz * 0.16f;
                    const float c_sun = fbm((cx + sx_off) * 0.95f + wx * 0.65f, (cz + sz_off) * 0.95f + wz * 0.65f, 4);
                    const float lit = std::clamp(0.62f + (c_raw - c_sun) * 2.4f + std::max(sun_dot, 0.0f) * 0.22f, 0.25f, 1.0f);
                    const float silver = std::pow(std::max(sun_dot, 0.0f), 10.0f) * (1.0f - c_density * 0.6f) * 0.25f;

                    std::array<float, 3> c_bright{};
                    std::array<float, 3> c_shade{};
                    if (def.night) {
                        for (int k = 0; k < 3; ++k) {
                            c_bright[k] = def.horizon_color[k] * 0.65f + 0.05f;
                            c_shade[k] = def.sky_color[k] * 0.45f;
                        }
                    } else {
                        for (int k = 0; k < 3; ++k) {
                            c_bright[k] = std::min(1.0f, 0.92f + def.sun_color[k] * 0.08f + silver);
                            c_shade[k] = def.sky_color[k] * 0.42f + def.horizon_color[k] * 0.40f;
                        }
                    }

                    // Blend wispy cirrus first, then volumetric cumulus deck on top.
                    if (cirrus > 1e-4f) {
                        for (int k = 0; k < 3; ++k) col[k] = col[k] * (1.0f - cirrus) + c_bright[k] * cirrus;
                    }
                    const float cov = std::clamp(c_density * (def.night ? 0.45f : 0.78f), 0.0f, 0.85f);
                    if (cov > 1e-4f) {
                        for (int k = 0; k < 3; ++k) {
                            const float cc = c_shade[k] * (1.0f - lit) + c_bright[k] * lit;
                            col[k] = col[k] * (1.0f - cov) + cc * cov;
                        }
                    }

                    // Sparse crisp stars on night tracks.
                    if (def.night && dy > 0.15f && cov < 0.12f) {
                        const float st = hash2(int(px) * 17 + int(name_hash & 31u), int(py) * 31);
                        if (st > 0.9965f) {
                            const float mag = ((st - 0.9965f) / 0.0035f) * smoothstep(0.15f, 0.45f, dy);
                            for (int k = 0; k < 3; ++k) col[k] = std::min(1.0f, col[k] + mag * 0.85f);
                        }
                    }
                }
            }

            texels[size_t(py) * size_t(kTexW) + size_t(px)] = rgba8(col[0], col[1], col[2], 1.0f);
        }
    }

    scene::Texture sky_tex;
    sky_tex.name = "procedural_sky";
    sky_tex.width = kTexW;
    sky_tex.height = kTexH;
    sky_tex.rgba = std::move(texels);
    sky_tex.clamp_u = false;
    sky_tex.clamp_v = true;
    sky_tex.no_mips = false;
    sky_tex.nearest = false;
    m.textures.push_back(std::move(sky_tex));

    scene::Mesh mesh;
    mesh.name = "procedural_sky";
    mesh.node = 0;

    constexpr int kRings = 16;
    constexpr int kSectors = 32;
    // Drawn as a background item centered on the camera; 30 m stays strictly inside even the
    // split-screen rear-view mirror frustum (far = 60 m) while rendering identically at infinity.
    constexpr float kRadius = 30.0f;
    for (int r = 0; r <= kRings; ++r) {
        // Elevation from -15 deg (below horizon) to +90 deg (zenith)
        const float t = float(r) / float(kRings);
        const float elev = (-15.0f + 105.0f * t) * (kPi / 180.0f);
        const float y = std::sin(elev) * kRadius;
        const float rad = std::cos(elev) * kRadius;
        const float v_coord = 1.0f - t;
        for (int s = 0; s <= kSectors; ++s) {
            const float u_coord = float(s) / float(kSectors);
            const float az = 2.0f * kPi * u_coord;
            scene::Vertex v;
            v.pos[0] = std::cos(az) * rad;
            v.pos[1] = y;
            v.pos[2] = std::sin(az) * rad;
            v.normal[0] = -std::cos(az) * std::cos(elev);
            v.normal[1] = -std::sin(elev);
            v.normal[2] = -std::sin(az) * std::cos(elev);
            v.uv[0] = u_coord;
            v.uv[1] = v_coord;
            v.color = 0xFFFFFFFFu;
            mesh.vertices.push_back(v);
        }
    }
    const u32 stride = u32(kSectors + 1);
    for (int r = 0; r < kRings; ++r) {
        for (int s = 0; s < kSectors; ++s) {
            const u32 i0 = u32(r) * stride + u32(s);
            const u32 i1 = i0 + 1;
            const u32 i2 = i0 + stride;
            const u32 i3 = i2 + 1;
            // Inside of sphere faces inward
            mesh.indices.push_back(i0), mesh.indices.push_back(i1), mesh.indices.push_back(i2);
            mesh.indices.push_back(i1), mesh.indices.push_back(i3), mesh.indices.push_back(i2);
        }
    }
    scene::Primitive prim;
    prim.first_index = 0;
    prim.index_count = u32(mesh.indices.size());
    prim.texture = 0;
    prim.flags = scene::kUnlit | scene::kDoubleSided | scene::kClampV;
    mesh.primitives.push_back(prim);
    m.meshes.push_back(std::move(mesh));
    m.compute_bounds();
    return m;
}

// Extracts closed wall chains from a WALL_* mesh's horizontal bottom edges, oriented so the face
// normal points toward the track (matching sim::Walls sweep_segment in collide.cpp).
void append_wall_chains(const std::vector<std::array<Vec3, 3>>& tris, std::vector<Runway::WallVertex>& out_walls) {
    struct Edge {
        Vec3 a, b;
        bool used = false;
    };
    std::vector<Edge> edges;
    for (const auto& tri : tris) {
        const Vec3 &p0 = tri[0], &p1 = tri[1], &p2 = tri[2];
        if (!is_finite(p0) || !is_finite(p1) || !is_finite(p2)) continue;
        const float ux = p1.x - p0.x, uy = p1.y - p0.y, uz = p1.z - p0.z;
        const float vx = p2.x - p0.x, vy = p2.y - p0.y, vz = p2.z - p0.z;
        const float nx = uy * vz - uz * vy;
        const float ny = uz * vx - ux * vz;
        const float nz = ux * vy - uy * vx;
        const float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (!std::isfinite(len) || len < 1e-6f) continue;
        // Skip near-horizontal cap triangles; keep wall faces.
        if (std::fabs(ny / len) > 0.7f) continue;

        // Pick the lowest horizontal edge of this triangle (the edge closest to the ground).
        const std::pair<Vec3, Vec3> cand[3] = {{p0, p1}, {p1, p2}, {p2, p0}};
        int best = -1;
        float best_y = 1e30f;
        for (int k = 0; k < 3; ++k) {
            const float dx = cand[k].second.x - cand[k].first.x;
            const float dz = cand[k].second.z - cand[k].first.z;
            const float horiz = std::sqrt(dx * dx + dz * dz);
            const float dy = std::fabs(cand[k].second.y - cand[k].first.y);
            if (horiz < 0.05f || dy > horiz * 1.5f) continue;
            const float avg_y = 0.5f * (cand[k].first.y + cand[k].second.y);
            if (avg_y < best_y) best_y = avg_y, best = k;
        }
        if (best < 0) continue;
        Vec3 a = cand[best].first, b = cand[best].second;
        // Orient a -> b so that dz * nx - dx * nz > 0 (collide.cpp sweep_segment: inside = left in (x, -z)).
        const float dx = b.x - a.x, dz = b.z - a.z;
        if (dz * nx - dx * nz < 0.0f) std::swap(a, b);
        edges.push_back({a, b, false});
    }

    constexpr float kMatchDist = 0.2f; // within 20 cm in XZ
    constexpr float kMatchDistSq = kMatchDist * kMatchDist;
    constexpr float kMatchMaxDy = 1.5f; // keep vertically stacked overpass walls from welding together
    auto cell_coord = [](float v) -> s32 {
        const double c = std::floor(double(v) / double(kMatchDist));
        if (!std::isfinite(c)) return 0;
        return s32(std::clamp(c, -1e9, 1e9));
    };
    auto cell_key = [](s32 cx, s32 cz) -> u64 {
        return (u64(u32(cx)) << 32) | u64(u32(cz));
    };
    auto near_pt = [](const Vec3& p, const Vec3& q) {
        const float dx = p.x - q.x, dz = p.z - q.z;
        return dx * dx + dz * dz < kMatchDistSq && std::fabs(p.y - q.y) < kMatchMaxDy;
    };

    // Spatial hash indexes on edge endpoints for O(N) chaining on dense AC wall meshes.
    std::unordered_map<u64, std::vector<size_t>> start_grid, end_grid;
    start_grid.reserve(edges.size());
    end_grid.reserve(edges.size());
    for (size_t j = 0; j < edges.size(); ++j) {
        start_grid[cell_key(cell_coord(edges[j].a.x), cell_coord(edges[j].a.z))].push_back(j);
        end_grid[cell_key(cell_coord(edges[j].b.x), cell_coord(edges[j].b.z))].push_back(j);
    }

    auto take_match = [&](std::unordered_map<u64, std::vector<size_t>>& grid, const Vec3& target, bool match_a) -> size_t {
        const s32 cx = cell_coord(target.x);
        const s32 cz = cell_coord(target.z);
        size_t best_j = edges.size();
        float best_d2 = kMatchDistSq;
        for (s32 oz = -1; oz <= 1; ++oz) {
            for (s32 ox = -1; ox <= 1; ++ox) {
                auto it = grid.find(cell_key(cx + ox, cz + oz));
                if (it == grid.end()) continue;
                auto& bucket = it->second;
                size_t k = 0;
                while (k < bucket.size()) {
                    const size_t j = bucket[k];
                    if (edges[j].used) {
                        bucket[k] = bucket.back();
                        bucket.pop_back();
                        continue;
                    }
                    const Vec3& pt = match_a ? edges[j].a : edges[j].b;
                    const float dx = target.x - pt.x, dz = target.z - pt.z;
                    const float d2 = dx * dx + dz * dz;
                    if (d2 < best_d2 && std::fabs(target.y - pt.y) < kMatchMaxDy) {
                        best_d2 = d2;
                        best_j = j;
                    }
                    ++k;
                }
            }
        }
        if (best_j < edges.size()) edges[best_j].used = true;
        return best_j;
    };

    // Chain directed edges end-to-start into polylines.
    for (size_t i = 0; i < edges.size(); ++i) {
        if (edges[i].used) continue;
        edges[i].used = true;
        std::deque<Vec3> chain = {edges[i].a, edges[i].b};
        // Extend forward
        while (!near_pt(chain.front(), chain.back())) {
            const size_t j = take_match(start_grid, chain.back(), true);
            if (j >= edges.size()) break;
            chain.push_back(edges[j].b);
        }
        // Extend backward if not yet closed
        while (!near_pt(chain.front(), chain.back())) {
            const size_t j = take_match(end_grid, chain.front(), false);
            if (j >= edges.size()) break;
            chain.push_front(edges[j].a);
        }
        const bool closed = chain.size() >= 3 && near_pt(chain.front(), chain.back());
        if (closed) chain.pop_back();
        if (chain.size() < 2) continue;
        if (out_walls.size() + chain.size() > 32767) break; // s16 wall_indices limit

        const u32 len = u32(chain.size());
        for (u32 k = 0; k < len; ++k) {
            u32 tag = 0;
            if (k == 0) tag = u32(u16(s16(len)));
            else if (k + 1 == len) {
                tag = u32(u16(s16(-int(len))));
                // For open polylines, flag the wrap-around closing segment as non-colliding (bit 1 of high half).
                if (!closed) tag |= (2u << 16);
            }
            out_walls.push_back({chain[k], tag});
        }
    }
}

// Populates Runway::wall_indices and Triangle::flags ((count << 24) | first) so sim::Walls
// tests every nearby wall segment for the triangle under a car.
void index_walls_per_triangle(Runway& r) {
    r.wall_indices.clear();
    if (r.wall_vertices.empty() || r.triangles.empty()) return;

    const auto segs = r.wall_segments();
    struct SegBox {
        s16 idx;
        float x0, z0, x1, z1;
        float y0, y1;
    };
    std::vector<SegBox> boxes;
    boxes.reserve(segs.size());
    for (const auto& [a, b] : segs) {
        if (a > 32767 || (r.wall_vertices[a].tag & (2u << 16)) != 0) continue;
        const Vec3 &pa = r.wall_vertices[a].pos, &pb = r.wall_vertices[b].pos;
        if (!is_finite(pa) || !is_finite(pb)) continue;
        boxes.push_back({s16(a), std::min(pa.x, pb.x), std::min(pa.z, pb.z), std::max(pa.x, pb.x), std::max(pa.z, pb.z),
                         std::min(pa.y, pb.y), std::max(pa.y, pb.y)});
    }
    if (boxes.empty()) return;

    // Spatial hash grid for fast lookup while indexing.
    // Clamp wall insertion to the road's expanded bounds and divert extreme-span segments to
    // `large_boxes` so stray coordinates cannot blow up grid memory.
    constexpr double kCell = 25.0;
    constexpr float kMargin = 25.0f;
    constexpr s64 kMaxCellsPerEntry = 1024;
    const float road_x0 = r.min.x - kMargin, road_x1 = r.max.x + kMargin;
    const float road_z0 = r.min.z - kMargin, road_z1 = r.max.z + kMargin;
    auto to_cell = [&](double v) -> s64 {
        const double c = std::floor(v / kCell);
        if (!std::isfinite(c)) return 0;
        return s64(std::clamp(c, -1e9, 1e9));
    };

    std::map<std::pair<int, int>, std::vector<size_t>> grid;
    std::vector<size_t> large_boxes;
    for (size_t i = 0; i < boxes.size(); ++i) {
        const SegBox& sb = boxes[i];
        if (sb.x1 < road_x0 || sb.x0 > road_x1 || sb.z1 < road_z0 || sb.z0 > road_z1) continue;
        const s64 gx0 = to_cell(std::max(sb.x0, road_x0));
        const s64 gx1 = to_cell(std::min(sb.x1, road_x1));
        const s64 gz0 = to_cell(std::max(sb.z0, road_z0));
        const s64 gz1 = to_cell(std::min(sb.z1, road_z1));
        const s64 nx = gx1 - gx0 + 1, nz = gz1 - gz0 + 1;
        if (nx <= 0 || nz <= 0 || nx > kMaxCellsPerEntry || nz > kMaxCellsPerEntry || nx * nz > kMaxCellsPerEntry) {
            large_boxes.push_back(i);
            continue;
        }
        for (s64 gz = gz0; gz <= gz1; ++gz)
            for (s64 gx = gx0; gx <= gx1; ++gx) grid[{int(gx), int(gz)}].push_back(i);
    }

    std::vector<s16> hits;
    std::vector<u32> seen(boxes.size(), 0);
    u32 stamp = 0;
    for (Runway::Triangle& t : r.triangles) {
        const Vec3 &a = r.vertices[t.v[0]].pos, &b = r.vertices[t.v[1]].pos, &c = r.vertices[t.v[2]].pos;
        const float tx0 = std::min({a.x, b.x, c.x}) - kMargin, tx1 = std::max({a.x, b.x, c.x}) + kMargin;
        const float tz0 = std::min({a.z, b.z, c.z}) - kMargin, tz1 = std::max({a.z, b.z, c.z}) + kMargin;
        // Require vertical overlap with the road triangle so overpass/bridge barriers cannot hit cars below.
        const float ty0 = std::min({a.y, b.y, c.y}) - 1.5f, ty1 = std::max({a.y, b.y, c.y}) + 3.5f;
        hits.clear();
        if (++stamp == 0) {
            std::fill(seen.begin(), seen.end(), 0);
            stamp = 1;
        }
        auto try_box = [&](size_t bi) {
            if (hits.size() >= 255 || seen[bi] == stamp) return;
            seen[bi] = stamp;
            const SegBox& sb = boxes[bi];
            if (sb.x1 < tx0 || sb.x0 > tx1 || sb.z1 < tz0 || sb.z0 > tz1 || sb.y1 < ty0 || sb.y0 > ty1) return;
            hits.push_back(sb.idx);
        };
        for (size_t bi : large_boxes) try_box(bi);
        const s64 qx0 = to_cell(tx0), qx1 = to_cell(tx1);
        const s64 qz0 = to_cell(tz0), qz1 = to_cell(tz1);
        const s64 qnx = qx1 - qx0 + 1, qnz = qz1 - qz0 + 1;
        if (qnx > 0 && qnz > 0 && qnx <= kMaxCellsPerEntry && qnz <= kMaxCellsPerEntry && qnx * qnz <= kMaxCellsPerEntry) {
            for (s64 gz = qz0; gz <= qz1 && hits.size() < 255; ++gz) {
                for (s64 gx = qx0; gx <= qx1 && hits.size() < 255; ++gx) {
                    const auto it = grid.find({int(gx), int(gz)});
                    if (it == grid.end()) continue;
                    for (size_t bi : it->second) {
                        try_box(bi);
                        if (hits.size() >= 255) break;
                    }
                }
            }
        } else {
            // Very large triangle AABB: scan wall segments directly instead of iterating thousands of grid cells.
            for (size_t bi = 0; bi < boxes.size() && hits.size() < 255; ++bi) try_box(bi);
        }
        if (hits.empty() || r.wall_indices.size() + hits.size() > 0xFFFFFFu) {
            t.flags = 0;
            continue;
        }
        const u32 first = u32(r.wall_indices.size());
        r.wall_indices.insert(r.wall_indices.end(), hits.begin(), hits.end());
        t.flags = (u32(hits.size()) << 24) | (first & 0xFFFFFFu);
    }
}

// Populates Runway::checkpoint_lookup and Cluster::checkpoint_first / checkpoint_count so
// RoadGround::course_distance() and CourseLines::prepare() can locate the checkpoint gate pair
// containing any point on the road.
void index_checkpoints_per_cluster(Runway& r) {
    r.checkpoint_lookup.clear();
    const size_t ncp = r.checkpoints.size();
    if (ncp < 2 || r.clusters.empty()) return;

    struct CpBox {
        float x0, z0, x1, z1;
    };
    std::vector<CpBox> cp_boxes(ncp);
    for (size_t i = 0; i < ncp; ++i) {
        const Runway::Checkpoint& a = r.checkpoints[i];
        const Runway::Checkpoint& b = r.checkpoints[(i + 1) % ncp];
        cp_boxes[i] = {
            std::min({a.left.x, a.right.x, b.left.x, b.right.x}),
            std::min({a.left.z, a.right.z, b.left.z, b.right.z}),
            std::max({a.left.x, a.right.x, b.left.x, b.right.x}),
            std::max({a.left.z, a.right.z, b.left.z, b.right.z}),
        };
    }

    constexpr float kMargin = 10.0f;
    for (Runway::Cluster& c : r.clusters) {
        c.checkpoint_first = 0;
        c.checkpoint_count = 0;
        if (c.triangles.empty() || r.checkpoint_lookup.size() >= 0xFFFFu) continue;
        float x0 = 1e30f, z0 = 1e30f, x1 = -1e30f, z1 = -1e30f;
        for (u16 ti : c.triangles) {
            const Runway::Triangle& t = r.triangles[ti];
            for (u16 vi : t.v) {
                const Vec3& p = r.vertices[vi].pos;
                x0 = std::min(x0, p.x), x1 = std::max(x1, p.x);
                z0 = std::min(z0, p.z), z1 = std::max(z1, p.z);
            }
        }
        x0 -= kMargin, x1 += kMargin, z0 -= kMargin, z1 += kMargin;

        const size_t first = r.checkpoint_lookup.size();
        for (size_t i = 0; i < ncp && r.checkpoint_lookup.size() < 0xFFFFu; ++i) {
            const CpBox& cb = cp_boxes[i];
            if (cb.x1 < x0 || cb.x0 > x1 || cb.z1 < z0 || cb.z0 > z1) continue;
            r.checkpoint_lookup.push_back(u16(i));
        }
        const size_t count = r.checkpoint_lookup.size() - first;
        if (count > 0) {
            c.checkpoint_first = u16(first);
            c.checkpoint_count = u16(std::min<size_t>(count, 0xFFFFu));
        }
    }
}

// Extracts ordered world-space vertices from a glTF mesh primitive (LINE_STRIP, LINES, POINTS, or TRIANGLES)
// for an AI_LINE spline node.
void extract_mesh_polyline(const Glb& g, int mesh_idx, const Mat4& world, std::vector<AiSample>& out) {
    const Value& mesh = g.doc["meshes"][size_t(mesh_idx)];
    if (!mesh.is_object()) return;
    const Value& prims = mesh["primitives"];
    for (size_t pi = 0; pi < prims.size(); ++pi) {
        const Value& pr = prims[pi];
        const Value& attrs = pr["attributes"];
        if (!attrs.has("POSITION")) continue;
        const Glb::Accessor pos_acc = g.accessor(attrs["POSITION"].integer());
        auto push_vert = [&](size_t i) {
            if (i >= pos_acc.count) return;
            const float lp[3] = {pos_acc.get(i, 0), pos_acc.get(i, 1), pos_acc.get(i, 2)};
            float wp[3];
            world.point(lp, wp);
            out.push_back({wp[0], wp[1], wp[2], 3.5f, 3.5f, 0.0f});
        };
        if (pr.has("indices")) {
            const Glb::Accessor idx_acc = g.accessor(pr["indices"].integer());
            for (size_t i = 0; i < idx_acc.count; ++i) push_vert(idx_acc.index(i));
        } else {
            for (size_t i = 0; i < pos_acc.count; ++i) push_vert(i);
        }
    }
}

// Parses an external ai_line.csv (`x,y,z[,left_w[,right_w[,speed_mps]]]`) into world-space samples
// so tracks with sparse AC_TIME_* gates (< 16 CP_*) can synthesize dense lap checkpoints.
std::vector<AiSample> parse_ai_csv_samples(std::string_view csv) {
    if (csv.size() >= 3 && u8(csv[0]) == 0xEF && u8(csv[1]) == 0xBB && u8(csv[2]) == 0xBF) csv.remove_prefix(3);
    auto trim_sv = [](std::string_view s) {
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
        while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
        return s;
    };
    auto parse_f = [&](std::string_view tok, float& out) -> bool {
        const std::string t(trim_sv(tok));
        if (t.empty()) return false;
        char* end = nullptr;
        const double v = std::strtod(t.c_str(), &end);
        if (!end || *end != '\0' || !std::isfinite(v)) return false;
        out = float(v);
        return true;
    };
    std::vector<AiSample> samples;
    bool first_data = true;
    size_t pos = 0;
    while (pos < csv.size()) {
        size_t end = csv.find('\n', pos);
        if (end == std::string_view::npos) end = csv.size();
        const std::string_view line = trim_sv(csv.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;
        if (first_data) {
            first_data = false;
            if (std::isalpha(static_cast<unsigned char>(line[0]))) continue;
        }
        float vals[6] = {0.0f, 0.0f, 0.0f, 3.5f, 3.5f, 0.0f};
        int col = 0;
        bool ok = true;
        size_t cpos = 0;
        while (cpos <= line.size() && col < 6) {
            size_t comma = line.find(',', cpos);
            if (comma == std::string_view::npos) comma = line.size();
            const std::string_view tok = trim_sv(line.substr(cpos, comma - cpos));
            if (!tok.empty()) {
                if (!parse_f(tok, vals[col])) {
                    ok = false;
                    break;
                }
            } else if (col < 3) {
                ok = false;
                break;
            }
            ++col;
            if (comma == line.size()) break;
            cpos = comma + 1;
        }
        if (ok && col >= 3) samples.push_back({vals[0], vals[1], vals[2], vals[3], vals[4], vals[5]});
    }
    return samples;
}

} // namespace

Bytes make_synthetic_env0(const db::ModCourseDef& def) {
    Bytes b(0x1800, 0);
    b[0] = 'E', b[1] = 'n', b[2] = 'v', b[3] = '0';

    // Flags at +0x10: bit 0 = car light 0, bit 10 (0x400) = sun disc & glare (daytime),
    // bit 11 = scene light 0, bit 15 = night.
    // Glow filter (+0x1750) stays zeroed (disabled for Quest 3 performance).
    u32 flags = 1u | (1u << 11);
    if (def.night) flags |= 0x8000u;
    else flags |= 0x400u;
    put32(b, 0x10, flags);

    putf(b, 0x20, def.far_clip);
    // Reflection factors (+0x30 fresnel, +0x34 strength) and picture scale (+0x38 = 1.0, +0x3C = 128).
    putf(b, 0x30, 0.5f);
    putf(b, 0x34, 0.35f);
    putf(b, 0x38, 1.0f);
    putf(b, 0x3C, 128.0f);
    putf(b, 0x4C, 1.0f); // brake disc glow gain
    if (def.night) putf(b, 0x58, 0.8f); // headlamp pool

    // Fog (+0x60 RGB, +0x70 distance A, +0x74 min visibility b)
    putf3(b, 0x60, def.fog_color);
    putf(b, 0x70, def.fog_distance);
    putf(b, 0x74, def.fog_min);

    // Direction towards the sun (matches SunParams::direction())
    const float el = -def.sun_elevation * (kPi / 180.0f);
    const float az = -def.sun_azimuth * (kPi / 180.0f);
    const std::array<float, 3> sun_dir{std::sin(az) * std::cos(el), -std::sin(el), std::cos(az) * std::cos(el)};
    const std::array<float, 3> spec{def.sun_color[0] * 0.7f, def.sun_color[1] * 0.7f, def.sun_color[2] * 0.7f};

    // Car light 0 (+0xD0)
    putf3(b, 0xD0, sun_dir);
    putf3(b, 0xE0, def.ambient_color);
    putf3(b, 0xF0, def.sun_color);
    putf3(b, 0x100, spec);
    putf(b, 0xD0 + 0x50, 180.0f); // cutoff
    putf(b, 0xD0 + 0x54, 1.0f);   // c0

    // Sun glare & disc params (+0x9C0..+0x9E8)
    putf3(b, 0x9C0, def.sun_color);
    putf(b, 0x9CC, def.night ? 0.0f : 0.45f);  // glare weight
    putf(b, 0x9D0, def.night ? 0.0f : 0.28f);  // glare angular half-size
    putf(b, 0x9D4, def.night ? 0.0f : 0.045f); // sun disc angular radius
    putf(b, 0x9D8, def.night ? 0.0f : 0.90f);  // sun disc gain
    putf(b, 0x9DC, def.sun_elevation);
    putf(b, 0x9E0, def.sun_azimuth);
    put32(b, 0x9E4, 0u);                       // style 0: race/glare.img
    putf(b, 0x9E8, 8.0f);                      // occlusion test box (px)

    // Car shadows (+0xA60..+0xA78, +0xAB0 / +0xAB8)
    const float shadow_alpha = def.night ? def.shadow_alpha : std::clamp(std::max(def.shadow_alpha, 0.75f), 0.0f, 0.92f);
    putf3(b, 0xA60, {0.0f, 0.0f, 0.0f});
    putf(b, 0xA6C, shadow_alpha);
    putf(b, 0xA70, def.sun_elevation);
    putf(b, 0xA74, def.sun_azimuth);
    putf(b, 0xA78, def.shadow_length);
    putf(b, 0xAB0, 1.0f);
    putf(b, 0xAB8, 0.5f);

    // Mirror fog (+0xA90..+0xAA4)
    putf3(b, 0xA90, def.fog_color);
    putf(b, 0xAA0, 120.0f);
    putf(b, 0xAA4, 0.25f);

    // Road shade scaling (+0xAB4..+0xACC)
    putf(b, 0xAB4, 1.0f), putf(b, 0xABC, 1.0f);
    putf(b, 0xAC0, 1.0f), putf(b, 0xAC4, 1.0f);
    putf(b, 0xAC8, 1.0f), putf(b, 0xACC, 1.0f);

    // Scene light 0 (+0xAD0): crisp directional sun contrast in daytime while preserving night tracks.
    const float scene_sun_gain = def.night ? 1.0f : 1.15f;
    const std::array<float, 3> scene_diffuse{
        def.sun_color[0] * scene_sun_gain,
        def.sun_color[1] * scene_sun_gain,
        def.sun_color[2] * scene_sun_gain,
    };
    putf3(b, 0xAD0, sun_dir);
    putf3(b, 0xAE0, def.ambient_color);
    putf3(b, 0xAF0, scene_diffuse);
    putf3(b, 0xB00, spec);

    // Panorama lookup (+0xEC0) & view flags (+0xF30)
    putf(b, 0xEC0, 4.0f), putf(b, 0xEC4, 0.25f);
    put32(b, 0xF30, 0xFFFFFFFFu), put32(b, 0xF34, 0xFFFFFFFFu), put32(b, 0xF38, 0xFFFFFFFFu);

    // Car lamp strengths (+0x1794..+0x17A0)
    putf(b, 0x1794, 1.0f), putf(b, 0x1798, 1.0f), putf(b, 0x179C, 1.0f), putf(b, 0x17A0, 1.0f);

    return b;
}

GltfCourse load_gltf_course(ByteSpan glb_bytes, const db::ModCourseDef& def, const std::string& name) {
    const Glb g = parse_glb(glb_bytes);
    GltfCourse out;
    out.scenery.name = name + "/scenery";
    out.sky.name = name + "/sky";

    // Decode all embedded PNG/KTX2 textures once, shared by index with scenery/sky models.
    const Value& j_textures = g.doc["textures"];
    const Value& j_images = g.doc["images"];
    const Value& j_samplers = g.doc["samplers"];
    std::vector<int> tex_to_scenery(j_textures.size(), -1);
    std::vector<int> tex_to_sky(j_textures.size(), -1);

    auto basisu_source = [](const Value& jt) -> int {
        const Value& ext = jt["extensions"];
        if (!ext.is_object()) return -1;
        const Value& b = ext["KHR_texture_basisu"];
        if (!b.is_object() || !b.has("source")) return -1;
        return b["source"].integer(-1);
    };

    auto apply_sampler = [&](const Value& jt, scene::Texture& t) {
        if (!jt.has("sampler")) return;
        const int si = jt["sampler"].integer();
        if (si >= 0 && size_t(si) < j_samplers.size()) {
            const Value& js = j_samplers[size_t(si)];
            if (js.has("wrapS") && js["wrapS"].integer() == 33071) t.clamp_u = true;
            if (js.has("wrapT") && js["wrapT"].integer() == 33071) t.clamp_v = true;
        }
    };

    auto decode_image = [&](int gltf_tex, int img_idx, bool allow_fallback_skip, std::string& warn) -> std::optional<scene::Texture> {
        if (img_idx < 0 || size_t(img_idx) >= j_images.size()) return std::nullopt;
        const Value& ji = j_images[size_t(img_idx)];
        if (!ji.has("bufferView")) return std::nullopt;
        const std::string mime = ji["mimeType"].string();
        try {
            const ByteSpan img_bytes = g.view(ji["bufferView"].integer());
            if (mime == "image/ktx2" || gt3r::is_ktx2(img_bytes)) {
                gt3r::Ktx2Image ktx = gt3r::parse_ktx2(img_bytes, kMaxCourseTextureDim);
                if (ktx.face_count != 1) {
                    if (!allow_fallback_skip) {
                        warn = "Course " + name + ": texture " + std::to_string(gltf_tex) +
                               " uses non-2D KTX2 (faceCount=" + std::to_string(static_cast<unsigned>(ktx.face_count)) +
                               "); skipping";
                    }
                    return std::nullopt;
                }
                if (!gt3r::texture_pack::supports_ktx2_format(ktx.format)) {
                    if (!allow_fallback_skip) {
                        warn = "Course " + name + ": texture " + std::to_string(gltf_tex) +
                               " uses KTX2 ASTC (vkFormat " + std::to_string(static_cast<unsigned>(ktx.format)) +
                               ") not supported on this GPU; skipping";
                    }
                    return std::nullopt;
                }
                scene::Texture t;
                t.name = ji["name"].string();
                t.width = ktx.width;
                t.height = ktx.height;
                t.ktx2 = std::make_shared<const gt3r::Ktx2Image>(std::move(ktx));
                return t;
            }
            if (!mime.empty() && mime != "image/png") {
                warn = "Course " + name + ": texture " + std::to_string(gltf_tex) +
                       " has unsupported mimeType '" + mime + "' (use PNG or KTX2)";
                return std::nullopt;
            }
            gt3r::PngImage png = gt3r::decode_png(img_bytes, kMaxCourseTextureDim);
            scene::Texture t;
            t.name = ji["name"].string();
            t.width = png.width;
            t.height = png.height;
            t.rgba = std::move(png.rgba);
            return t;
        } catch (const std::exception& e) {
            warn = "Course " + name + ": failed to decode texture " + std::to_string(gltf_tex) + ": " + e.what();
            return std::nullopt;
        }
    };

    // Decode embedded PNG/KTX2 textures in parallel before walking the scene graph.
    const size_t tex_count = j_textures.size();
    std::vector<std::optional<scene::Texture>> decoded_textures(tex_count);
    if (tex_count > 0) {
        std::vector<std::string> decode_warnings(tex_count);
        auto decode_one = [&](size_t ti) {
            const Value& jt = j_textures[ti];
            const int basisu_src = basisu_source(jt);
            const int base_src = jt.has("source") ? jt["source"].integer(-1) : -1;
            const bool has_separate_fallback = base_src >= 0 && base_src != basisu_src;

            std::optional<scene::Texture> decoded;
            if (basisu_src >= 0) decoded = decode_image(int(ti), basisu_src, has_separate_fallback, decode_warnings[ti]);
            if (!decoded && base_src >= 0) decoded = decode_image(int(ti), base_src, false, decode_warnings[ti]);
            if (!decoded) return;

            apply_sampler(jt, *decoded);
            decoded_textures[ti] = std::move(*decoded);
        };

        const size_t hw = std::max<size_t>(1, std::thread::hardware_concurrency());
        const size_t n_threads = std::min(std::min(hw, size_t(8)), tex_count);
        if (n_threads <= 1) {
            for (size_t ti = 0; ti < tex_count; ++ti) decode_one(ti);
        } else {
            std::atomic<size_t> next_ti{0};
            auto worker = [&] {
                for (;;) {
                    const size_t ti = next_ti.fetch_add(1, std::memory_order_relaxed);
                    if (ti >= tex_count) break;
                    decode_one(ti);
                }
            };
            std::vector<std::thread> threads;
            threads.reserve(n_threads - 1);
            for (size_t i = 0; i + 1 < n_threads; ++i) {
                try {
                    threads.emplace_back(worker);
                } catch (const std::system_error&) {
                    break;
                }
            }
            worker();
            for (std::thread& th : threads) th.join();
        }
        for (const std::string& w : decode_warnings)
            if (!w.empty()) LOG_WARN("%s", w.c_str());
    }

    auto get_texture = [&](int gltf_tex, scene::Model& target, std::vector<int>& cache) -> int {
        if (gltf_tex < 0 || size_t(gltf_tex) >= j_textures.size()) return -1;
        if (cache[size_t(gltf_tex)] >= 0) return cache[size_t(gltf_tex)];
        scene::Texture tex;
        if (decoded_textures[size_t(gltf_tex)].has_value()) {
            tex = std::move(*decoded_textures[size_t(gltf_tex)]);
            decoded_textures[size_t(gltf_tex)].reset();
        } else if (&target == &out.sky && tex_to_scenery[size_t(gltf_tex)] >= 0) {
            tex = out.scenery.textures[size_t(tex_to_scenery[size_t(gltf_tex)])];
        } else if (&target == &out.scenery && tex_to_sky[size_t(gltf_tex)] >= 0) {
            tex = out.sky.textures[size_t(tex_to_sky[size_t(gltf_tex)])];
        } else {
            return -1;
        }
        const int idx = int(target.textures.size());
        target.textures.push_back(std::move(tex));
        cache[size_t(gltf_tex)] = idx;
        return idx;
    };

    const Value& j_materials = g.doc["materials"];
    const Value& j_nodes = g.doc["nodes"];
    const Value& j_meshes = g.doc["meshes"];

    struct GridMarker {
        int index = 0;
        Vec3 pos;
        float heading = 0;
    };
    struct CpMarker {
        int index = 0;
        Vec3 left, middle, right;
        bool has_ends = false;
        Vec3 right_axis{1, 0, 0};
        float half_width = 30.0f;
    };
    struct AiMarker {
        int index = 0;
        AiSample sample;
    };
    std::vector<GridMarker> grid_markers;
    std::vector<CpMarker> cp_markers;
    std::vector<AiMarker> ai_markers;
    std::vector<AiSample> ai_mesh_samples;
    std::vector<RawColTriangle> raw_col_tris;
    std::vector<std::array<Vec3, 3>> wall_tris;

    struct SectorKey {
        int x = 0;
        int z = 0;
        auto operator<=>(const SectorKey&) const = default;
    };
    struct SectorKeyHash {
        size_t operator()(const SectorKey& k) const noexcept {
            u64 h = (u64(u32(k.x)) << 32) | u64(u32(k.z));
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            h *= 0xc4ceb9fe1a85ec53ULL;
            h ^= h >> 33;
            return size_t(h);
        }
    };
    struct MaterialKey {
        u32 flags = 0;
        int texture = -1;
        u32 alpha_ref_bits = 0;
        auto operator<=>(const MaterialKey&) const = default;
    };
    struct MaterialKeyHash {
        size_t operator()(const MaterialKey& k) const noexcept {
            u64 h = (u64(k.flags) << 32) ^ u64(u32(k.texture));
            h ^= u64(k.alpha_ref_bits) * 0x9e3779b97f4a7c15ULL;
            h ^= h >> 33;
            h *= 0xff51afd7ed558ccdULL;
            h ^= h >> 33;
            return size_t(h);
        }
    };
    struct MaterialBucket {
        float alpha_ref = -1.0f;
        size_t first_order = ~size_t(0);
        std::vector<u32> indices;
    };
    struct SectorBucket {
        std::vector<scene::Vertex> vertices;
        std::unordered_map<MaterialKey, MaterialBucket, MaterialKeyHash> materials;
    };
    std::unordered_map<SectorKey, SectorBucket, SectorKeyHash> scenery_sectors;
    std::vector<scene::Mesh> blended_scenery_meshes;
    size_t scenery_source_nodes = 0;

    auto decode_primitive_material = [&](const Value& pr, scene::Model& target, std::vector<int>& tex_cache,
                                         bool force_unlit, float base_color[4], int& tex_idx,
                                         u32& flags, float& alpha_ref, bool& unlit) {
        base_color[0] = base_color[1] = base_color[2] = base_color[3] = 1.0f;
        tex_idx = -1;
        flags = 0;
        alpha_ref = -1.0f;
        unlit = force_unlit;
        if (pr.has("material")) {
            const int mi = pr["material"].integer();
            if (mi >= 0 && size_t(mi) < j_materials.size()) {
                const Value& mat = j_materials[size_t(mi)];
                const std::string mat_uname = upper(mat["name"].string());
                if (!force_unlit && is_road_overlay_name(mat_uname)) flags |= scene::kCoplanarOverlay;
                const Value& pbr = mat["pbrMetallicRoughness"];
                if (pbr.is_object()) {
                    if (pbr["baseColorFactor"].size() == 4)
                        for (int k = 0; k < 4; ++k) base_color[k] = float(pbr["baseColorFactor"][size_t(k)].number());
                    if (pbr["baseColorTexture"].is_object() && pbr["baseColorTexture"].has("index"))
                        tex_idx = get_texture(pbr["baseColorTexture"]["index"].integer(), target, tex_cache);
                    if (tex_idx >= 0) {
                        // Legacy ac2gt4 exports wrote AC's HDR ksDiffuse (typically 0.10..0.45) into
                        // uniform gray baseColorFactor on textured materials, crushing track exposure.
                        const float lo = std::min(base_color[0], std::min(base_color[1], base_color[2]));
                        const float hi = std::max(base_color[0], std::max(base_color[1], base_color[2]));
                        if (hi - lo <= 1e-3f && lo >= 0.08f && hi <= 0.65f) {
                            const float v = (base_color[0] + base_color[1] + base_color[2]) * (1.0f / 3.0f);
                            const float lifted = std::clamp(0.75f + (v - 0.08f) * (0.25f / 0.57f), 0.75f, 1.0f);
                            base_color[0] = base_color[1] = base_color[2] = lifted;
                        }
                    }
                }
                if (mat["extensions"].is_object() && mat["extensions"].has("KHR_materials_unlit")) unlit = true;
                if (mat["doubleSided"].boolean()) flags |= scene::kDoubleSided;
                const std::string am = mat["alphaMode"].string();
                if (am == "MASK") {
                    flags |= scene::kAlphaTest;
                    alpha_ref = mat.has("alphaCutoff") ? float(mat["alphaCutoff"].number()) : 0.5f;
                } else if (am == "BLEND") {
                    flags |= scene::kAlphaBlend | scene::kNoDepthWrite;
                }
            }
        }
        if (unlit) flags |= scene::kUnlit;
    };

    auto decode_primitive_geometry = [&](const Value& pr, const Mat4& world, const float base_color[4],
                                         std::vector<scene::Vertex>& out_verts, std::vector<u32>& out_indices) -> bool {
        const int mode = pr.has("mode") ? pr["mode"].integer() : 4;
        if (mode != 4) return false;
        const Value& attrs = pr["attributes"];
        if (!attrs.has("POSITION")) return false;

        const Glb::Accessor pos_acc = g.accessor(attrs["POSITION"].integer());
        const bool has_norm = attrs.has("NORMAL");
        const bool has_uv = attrs.has("TEXCOORD_0");
        const bool has_col = attrs.has("COLOR_0");
        const Glb::Accessor norm_acc = has_norm ? g.accessor(attrs["NORMAL"].integer()) : Glb::Accessor{};
        const Glb::Accessor uv_acc = has_uv ? g.accessor(attrs["TEXCOORD_0"].integer()) : Glb::Accessor{};
        const Glb::Accessor col_acc = has_col ? g.accessor(attrs["COLOR_0"].integer()) : Glb::Accessor{};

        // Inverse-transpose of the upper-left 3x3 for normal transformation (handles non-uniform scale & mirrors).
        const float a00 = world.m[0], a01 = world.m[4], a02 = world.m[8];
        const float a10 = world.m[1], a11 = world.m[5], a12 = world.m[9];
        const float a20 = world.m[2], a21 = world.m[6], a22 = world.m[10];
        const float c00 = a11 * a22 - a12 * a21;
        const float c01 = -(a10 * a22 - a12 * a20);
        const float c02 = a10 * a21 - a11 * a20;
        const float c10 = -(a01 * a22 - a02 * a21);
        const float c11 = a00 * a22 - a02 * a20;
        const float c12 = -(a00 * a21 - a01 * a20);
        const float c20 = a01 * a12 - a02 * a11;
        const float c21 = -(a00 * a12 - a02 * a10);
        const float c22 = a00 * a11 - a01 * a10;
        const float det = a00 * c00 + a01 * c01 + a02 * c02;
        const bool inv_ok = std::fabs(det) > 1e-12f;
        const float inv_det = inv_ok ? (1.0f / det) : 0.0f;

        out_verts.clear();
        out_verts.reserve(pos_acc.count);
        for (size_t i = 0; i < pos_acc.count; ++i) {
            scene::Vertex v;
            const float lp[3] = {pos_acc.get(i, 0), pos_acc.get(i, 1), pos_acc.get(i, 2)};
            world.point(lp, v.pos);
            if (has_norm && i < norm_acc.count) {
                const float ln[3] = {norm_acc.get(i, 0), norm_acc.get(i, 1), norm_acc.get(i, 2)};
                if (inv_ok) {
                    v.normal[0] = (c00 * ln[0] + c01 * ln[1] + c02 * ln[2]) * inv_det;
                    v.normal[1] = (c10 * ln[0] + c11 * ln[1] + c12 * ln[2]) * inv_det;
                    v.normal[2] = (c20 * ln[0] + c21 * ln[1] + c22 * ln[2]) * inv_det;
                } else {
                    world.dir(ln, v.normal);
                }
                const float nl = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
                if (nl > 1e-6f) v.normal[0] /= nl, v.normal[1] /= nl, v.normal[2] /= nl;
                else v.normal[0] = 0, v.normal[1] = 1, v.normal[2] = 0;
            } else {
                v.normal[0] = 0, v.normal[1] = 0, v.normal[2] = 0;
            }
            if (has_uv && i < uv_acc.count) {
                v.uv[0] = uv_acc.get(i, 0);
                v.uv[1] = uv_acc.get(i, 1);
            }
            float cr = base_color[0], cg = base_color[1], cb = base_color[2], ca = base_color[3];
            if (has_col && i < col_acc.count) {
                cr *= col_acc.get(i, 0);
                cg *= col_acc.get(i, 1);
                cb *= col_acc.get(i, 2);
                if (col_acc.comps >= 4) ca *= col_acc.get(i, 3);
            }
            v.color = rgba8(cr, cg, cb, ca);
            out_verts.push_back(v);
        }

        out_indices.clear();
        if (pr.has("indices")) {
            const Glb::Accessor idx_acc = g.accessor(pr["indices"].integer());
            out_indices.reserve(idx_acc.count);
            for (size_t i = 0; i + 2 < idx_acc.count; i += 3) {
                u32 a = idx_acc.index(i), b = idx_acc.index(i + 1), c = idx_acc.index(i + 2);
                if (a < pos_acc.count && b < pos_acc.count && c < pos_acc.count) {
                    if (det < 0.0f) std::swap(b, c);
                    out_indices.push_back(a);
                    out_indices.push_back(b);
                    out_indices.push_back(c);
                }
            }
        } else {
            out_indices.reserve(pos_acc.count);
            for (size_t i = 0; i + 2 < pos_acc.count; i += 3) {
                u32 a = u32(i), b = u32(i + 1), c = u32(i + 2);
                if (det < 0.0f) std::swap(b, c);
                out_indices.push_back(a);
                out_indices.push_back(b);
                out_indices.push_back(c);
            }
        }
        if (out_indices.empty()) return false;

        // Accumulate area-weighted face normals if NORMAL was absent (avoids overwriting shared vertices).
        if (!has_norm) {
            for (size_t i = 0; i + 2 < out_indices.size(); i += 3) {
                scene::Vertex &va = out_verts[out_indices[i]];
                scene::Vertex &vb = out_verts[out_indices[i + 1]];
                scene::Vertex &vc = out_verts[out_indices[i + 2]];
                const float ux = vb.pos[0] - va.pos[0], uy = vb.pos[1] - va.pos[1], uz = vb.pos[2] - va.pos[2];
                const float vx = vc.pos[0] - va.pos[0], vy = vc.pos[1] - va.pos[1], vz = vc.pos[2] - va.pos[2];
                const float nx = uy * vz - uz * vy, ny = uz * vx - ux * vz, nz = ux * vy - uy * vx;
                for (scene::Vertex* p : {&va, &vb, &vc}) p->normal[0] += nx, p->normal[1] += ny, p->normal[2] += nz;
            }
            for (scene::Vertex& v : out_verts) {
                const float nl = std::sqrt(v.normal[0] * v.normal[0] + v.normal[1] * v.normal[1] + v.normal[2] * v.normal[2]);
                if (nl > 1e-6f) v.normal[0] /= nl, v.normal[1] /= nl, v.normal[2] /= nl;
                else v.normal[0] = 0, v.normal[1] = 1, v.normal[2] = 0;
            }
        }
        return true;
    };

    auto append_sky_node = [&](int mesh_idx, int node_id, const std::string& node_name, const Mat4& world) {
        if (mesh_idx < 0 || size_t(mesh_idx) >= j_meshes.size()) return;
        const Value& jm = j_meshes[size_t(mesh_idx)];
        const Value& prims = jm["primitives"];
        if (prims.size() == 0) return;

        scene::Mesh out_mesh;
        out_mesh.name = node_name.empty() ? ("node_" + std::to_string(node_id)) : node_name;
        out_mesh.node = node_id;

        std::vector<scene::Vertex> prim_verts;
        std::vector<u32> prim_indices;
        for (size_t pi = 0; pi < prims.size(); ++pi) {
            const Value& pr = prims[pi];
            float base_color[4];
            int tex_idx = -1;
            u32 flags = 0;
            float alpha_ref = -1.0f;
            bool unlit = true;
            decode_primitive_material(pr, out.sky, tex_to_sky, true, base_color, tex_idx, flags, alpha_ref, unlit);
            if (!decode_primitive_geometry(pr, world, base_color, prim_verts, prim_indices)) continue;

            const u32 base_v = u32(out_mesh.vertices.size());
            const u32 first_idx = u32(out_mesh.indices.size());
            out_mesh.vertices.insert(out_mesh.vertices.end(), prim_verts.begin(), prim_verts.end());
            out_mesh.indices.reserve(out_mesh.indices.size() + prim_indices.size());
            for (u32 vi : prim_indices) out_mesh.indices.push_back(base_v + vi);

            scene::Primitive p;
            p.first_index = first_idx;
            p.index_count = u32(prim_indices.size());
            p.texture = tex_idx;
            p.flags = flags;
            p.alpha_ref = alpha_ref;
            out_mesh.primitives.push_back(p);
        }

        if (!out_mesh.primitives.empty()) out.sky.meshes.push_back(std::move(out_mesh));
    };

    auto append_scenery_node = [&](int mesh_idx, int node_id, const std::string& node_name, const Mat4& world) {
        if (mesh_idx < 0 || size_t(mesh_idx) >= j_meshes.size()) return;
        const Value& jm = j_meshes[size_t(mesh_idx)];
        const Value& prims = jm["primitives"];
        if (prims.size() == 0) return;
        ++scenery_source_nodes;

        scene::Mesh blended_mesh;
        blended_mesh.name = node_name.empty() ? ("blended_" + std::to_string(node_id)) : node_name;

        const bool node_is_overlay = is_road_overlay_name(upper(node_name));
        std::vector<scene::Vertex> prim_verts;
        std::vector<u32> prim_indices;
        for (size_t pi = 0; pi < prims.size(); ++pi) {
            const Value& pr = prims[pi];
            float base_color[4];
            int tex_idx = -1;
            u32 flags = 0;
            float alpha_ref = -1.0f;
            bool unlit = false;
            decode_primitive_material(pr, out.scenery, tex_to_scenery, false, base_color, tex_idx, flags, alpha_ref, unlit);
            if (node_is_overlay) flags |= scene::kCoplanarOverlay;
            if (!decode_primitive_geometry(pr, world, base_color, prim_verts, prim_indices)) continue;

            // Blended/transparent primitives are never merged across nodes/sectors so their
            // original draw order (decals, foliage cards, coplanar layers) is strictly preserved.
            // Keep kCoplanarOverlay restricted to actual road markings/decals (matched by node or
            // material name above) so fences, windows, banners and foliage never bleed through walls.
            if ((flags & scene::kAlphaBlend) != 0) {
                const u32 base_v = u32(blended_mesh.vertices.size());
                const u32 first_idx = u32(blended_mesh.indices.size());
                blended_mesh.vertices.insert(blended_mesh.vertices.end(), prim_verts.begin(), prim_verts.end());
                blended_mesh.indices.reserve(blended_mesh.indices.size() + prim_indices.size());
                for (u32 vi : prim_indices) blended_mesh.indices.push_back(base_v + vi);

                scene::Primitive p;
                p.first_index = first_idx;
                p.index_count = u32(prim_indices.size());
                p.texture = tex_idx;
                p.flags = flags;
                p.alpha_ref = alpha_ref;
                if ((flags & scene::kUnlit) == 0) {
                    p.material.valid = true;
                    p.material.ambient[0] = p.material.ambient[1] = p.material.ambient[2] = 0.35f;
                    p.material.diffuse[0] = p.material.diffuse[1] = p.material.diffuse[2] = 1.15f;
                }
                blended_mesh.primitives.push_back(p);
                continue;
            }

            MaterialKey mat_key;
            mat_key.flags = flags;
            mat_key.texture = tex_idx;
            if (flags & scene::kAlphaTest) {
                const float norm_ref = (alpha_ref == 0.0f) ? 0.0f : alpha_ref;
                std::memcpy(&mat_key.alpha_ref_bits, &norm_ref, sizeof(u32));
            }

            auto sector_of_tri = [&](u32 a, u32 b, u32 c) -> SectorKey {
                const float cx = (prim_verts[a].pos[0] + prim_verts[b].pos[0] + prim_verts[c].pos[0]) * (1.0f / 3.0f);
                const float cz = (prim_verts[a].pos[2] + prim_verts[b].pos[2] + prim_verts[c].pos[2]) * (1.0f / 3.0f);
                if (!std::isfinite(cx) || !std::isfinite(cz)) return SectorKey{0, 0};
                return SectorKey{int(std::floor(cx / kScenerySectorSize)), int(std::floor(cz / kScenerySectorSize))};
            };

            const SectorKey first_sec = sector_of_tri(prim_indices[0], prim_indices[1], prim_indices[2]);
            bool single_sector = true;
            for (size_t i = 3; i + 2 < prim_indices.size(); i += 3) {
                if (sector_of_tri(prim_indices[i], prim_indices[i + 1], prim_indices[i + 2]) != first_sec) {
                    single_sector = false;
                    break;
                }
            }

            if (single_sector) {
                SectorBucket& sec = scenery_sectors[first_sec];
                MaterialBucket& mb = sec.materials[mat_key];
                mb.alpha_ref = alpha_ref;
                mb.first_order = std::min(mb.first_order, scenery_source_nodes);
                mb.indices.reserve(mb.indices.size() + prim_indices.size());
                std::vector<u32> remap(prim_verts.size(), ~u32(0));
                for (u32 vi : prim_indices) {
                    u32& dst = remap[vi];
                    if (dst == ~u32(0)) {
                        dst = u32(sec.vertices.size());
                        sec.vertices.push_back(prim_verts[vi]);
                    }
                    mb.indices.push_back(dst);
                }
            } else {
                std::unordered_map<SectorKey, std::vector<u32>, SectorKeyHash> by_sector;
                SectorKey last_sec = first_sec;
                std::vector<u32>* last_dst = &by_sector[last_sec];
                for (size_t i = 0; i + 2 < prim_indices.size(); i += 3) {
                    const u32 a = prim_indices[i], b = prim_indices[i + 1], c = prim_indices[i + 2];
                    const SectorKey sk = sector_of_tri(a, b, c);
                    if (sk != last_sec) {
                        last_sec = sk;
                        last_dst = &by_sector[sk];
                    }
                    last_dst->push_back(a);
                    last_dst->push_back(b);
                    last_dst->push_back(c);
                }
                std::vector<u32> remap_idx(prim_verts.size(), 0);
                std::vector<u32> remap_stamp(prim_verts.size(), 0);
                u32 stamp = 0;
                for (const auto& [sec_key, tri_idx] : by_sector) {
                    ++stamp;
                    SectorBucket& sec = scenery_sectors[sec_key];
                    MaterialBucket& mb = sec.materials[mat_key];
                    mb.alpha_ref = alpha_ref;
                    mb.first_order = std::min(mb.first_order, scenery_source_nodes);
                    mb.indices.reserve(mb.indices.size() + tri_idx.size());
                    for (u32 vi : tri_idx) {
                        if (remap_stamp[vi] != stamp) {
                            remap_stamp[vi] = stamp;
                            remap_idx[vi] = u32(sec.vertices.size());
                            sec.vertices.push_back(prim_verts[vi]);
                        }
                        mb.indices.push_back(remap_idx[vi]);
                    }
                }
            }
        }
        if (!blended_mesh.primitives.empty()) blended_scenery_meshes.push_back(std::move(blended_mesh));
    };

    // Walk scene hierarchy (guard against cyclic graphs and extreme nesting).
    constexpr int kMaxNodeDepth = 128;
    std::vector<u8> visited(j_nodes.size(), 0);
    std::function<void(int, const Mat4&, int)> walk = [&](int idx, const Mat4& parent, int depth) {
        if (idx < 0 || size_t(idx) >= j_nodes.size()) return;
        if (depth >= kMaxNodeDepth || visited[size_t(idx)]) return;
        visited[size_t(idx)] = 1;
        const Value& node = j_nodes[size_t(idx)];
        const Mat4 world = parent * node_matrix(node);
        const std::string node_name = node["name"].string();
        const std::string uname = upper(node_name);
        const int mesh_idx = node.has("mesh") ? node["mesh"].integer() : -1;

        if (starts_with(uname, "COL_")) {
            if (mesh_idx >= 0) {
                const auto [bits, kind] = classify_col_surface(uname);
                std::vector<std::array<Vec3, 3>> tris;
                extract_mesh_triangles(g, mesh_idx, world, tris);
                raw_col_tris.reserve(raw_col_tris.size() + tris.size());
                for (const auto& tri : tris) {
                    RawColTriangle rt;
                    if (!orient_walkable_triangle(tri[0], tri[1], tri[2], rt.v)) continue;
                    rt.bits = bits;
                    rt.kind = kind;
                    raw_col_tris.push_back(rt);
                }
            }
        } else if (starts_with(uname, "WALL_")) {
            if (mesh_idx >= 0) extract_mesh_triangles(g, mesh_idx, world, wall_tris);
        } else if (starts_with(uname, "START_")) {
            GridMarker gm;
            gm.index = parse_trailing_index(uname, "START_");
            gm.pos = world.translation();
            // Blender +Y forward exports to glTF -Z forward. Runway::Place heading faces (sin h, cos h).
            const float local_fwd[3] = {0.0f, 0.0f, -1.0f};
            float wf[3];
            world.dir(local_fwd, wf);
            gm.heading = std::atan2(wf[0], wf[2]);
            grid_markers.push_back(gm);
        } else if (starts_with(uname, "CP_")) {
            CpMarker cp;
            cp.index = parse_trailing_index(uname, "CP_");
            if (mesh_idx >= 0) {
                std::vector<std::array<Vec3, 3>> tris;
                extract_mesh_triangles(g, mesh_idx, world, tris);
                if (!tris.empty()) {
                    // Find the two furthest-apart vertices in XZ as the gate's ends.
                    std::vector<Vec3> pts;
                    for (const auto& t : tris) pts.push_back(t[0]), pts.push_back(t[1]), pts.push_back(t[2]);
                    float best_d2 = -1.0f;
                    Vec3 p0 = pts[0], p1 = pts[0];
                    for (size_t a = 0; a < pts.size(); ++a)
                        for (size_t b = a + 1; b < pts.size(); ++b) {
                            const float dx = pts[b].x - pts[a].x, dz = pts[b].z - pts[a].z;
                            const float d2 = dx * dx + dz * dz;
                            if (d2 > best_d2) best_d2 = d2, p0 = pts[a], p1 = pts[b];
                        }
                    cp.left = p0;
                    cp.right = p1;
                    cp.middle = {(p0.x + p1.x) * 0.5f, (p0.y + p1.y) * 0.5f, (p0.z + p1.z) * 0.5f};
                    cp.has_ends = true;
                }
            }
            if (!cp.has_ends) {
                cp.middle = world.translation();
                const float local_x[3] = {1.0f, 0.0f, 0.0f};
                float wx[3];
                world.dir(local_x, wx);
                const float sx = std::sqrt(wx[0] * wx[0] + wx[2] * wx[2]);
                if (sx > 1e-4f) {
                    cp.right_axis = {wx[0] / sx, 0.0f, wx[2] / sx};
                    cp.half_width = sx > 2.0f ? sx : 30.0f;
                }
                cp.left = {cp.middle.x - cp.right_axis.x * cp.half_width, cp.middle.y, cp.middle.z - cp.right_axis.z * cp.half_width};
                cp.right = {cp.middle.x + cp.right_axis.x * cp.half_width, cp.middle.y, cp.middle.z + cp.right_axis.z * cp.half_width};
            }
            cp_markers.push_back(cp);
        } else if (starts_with(uname, "AI_LINE")) {
            if (mesh_idx >= 0) {
                extract_mesh_polyline(g, mesh_idx, world, ai_mesh_samples);
            } else {
                const Vec3 p = world.translation();
                const float local_x[3] = {1.0f, 0.0f, 0.0f};
                float wx[3];
                world.dir(local_x, wx);
                const float sx = std::sqrt(wx[0] * wx[0] + wx[2] * wx[2]);
                const float hw = sx > 1.5f ? std::min(sx, 30.0f) : 3.5f;
                ai_markers.push_back({parse_trailing_index(uname, "AI_LINE_"), {p.x, p.y, p.z, hw, hw, 0.0f}});
            }
        } else if (starts_with(uname, "SKY_")) {
            if (mesh_idx >= 0) append_sky_node(mesh_idx, 0, node_name, world);
        } else {
            if (mesh_idx >= 0) append_scenery_node(mesh_idx, idx, node_name, world);
        }

        const Value& children = node["children"];
        for (size_t i = 0; i < children.size(); ++i) walk(children[i].integer(), world, depth + 1);
    };

    const int scene_idx = g.doc.has("scene") ? g.doc["scene"].integer() : 0;
    const Value& scenes = g.doc["scenes"];
    if (scene_idx >= 0 && size_t(scene_idx) < scenes.size()) {
        const Value& roots = scenes[size_t(scene_idx)]["nodes"];
        for (size_t i = 0; i < roots.size(); ++i) walk(roots[i].integer(), Mat4{}, 0);
    } else {
        for (size_t i = 0; i < j_nodes.size(); ++i) walk(int(i), Mat4{}, 0);
    }

    decoded_textures.clear();

    // Assemble spatially batched opaque scenery sectors (one scene::Mesh per ~40 m XZ sector)
    // followed by blended meshes in their original GLB node order.
    int next_scenery_node = 0;
    size_t scenery_primitives = 0;
    out.scenery.meshes.reserve(scenery_sectors.size() + blended_scenery_meshes.size());
    std::vector<std::pair<SectorKey, SectorBucket*>> ordered_sectors;
    ordered_sectors.reserve(scenery_sectors.size());
    for (auto& [sec_key, sec] : scenery_sectors) ordered_sectors.emplace_back(sec_key, &sec);
    std::sort(ordered_sectors.begin(), ordered_sectors.end(),
              [](const auto& a, const auto& b) { return a.first < b.first; });
    for (auto& [sec_key, sec_ptr] : ordered_sectors) {
        SectorBucket& sec = *sec_ptr;
        if (sec.materials.empty()) continue;
        scene::Mesh mesh;
        mesh.name = "sector_" + std::to_string(sec_key.x) + "_" + std::to_string(sec_key.z);
        mesh.node = next_scenery_node++;
        mesh.vertices = std::move(sec.vertices);
        std::vector<std::pair<MaterialKey, MaterialBucket*>> ordered_mats;
        ordered_mats.reserve(sec.materials.size());
        size_t total_idx = 0;
        for (auto& [mk, mb] : sec.materials) {
            total_idx += mb.indices.size();
            ordered_mats.emplace_back(mk, &mb);
        }
        // Group opaque primitives before alpha-tested (MASK) ones and preserve original GLB draw
        // order within each group (non-overlays before overlays) so mark_coplanar_overlays() sees
        // road surfaces before coplanar lines, grids, and kerbs.
        std::sort(ordered_mats.begin(), ordered_mats.end(), [](const auto& a, const auto& b) {
            const bool a_mask = (a.first.flags & scene::kAlphaTest) != 0;
            const bool b_mask = (b.first.flags & scene::kAlphaTest) != 0;
            if (a_mask != b_mask) return !a_mask;
            const bool a_ovl = (a.first.flags & scene::kCoplanarOverlay) != 0;
            const bool b_ovl = (b.first.flags & scene::kCoplanarOverlay) != 0;
            if (a_ovl != b_ovl) return !a_ovl;
            if (a.second->first_order != b.second->first_order) return a.second->first_order < b.second->first_order;
            return a.first < b.first;
        });
        mesh.indices.reserve(total_idx);
        mesh.primitives.reserve(ordered_mats.size());
        for (const auto& [mk, mb_ptr] : ordered_mats) {
            const MaterialBucket& mb = *mb_ptr;
            if (mb.indices.empty()) continue;
            scene::Primitive p;
            p.first_index = u32(mesh.indices.size());
            p.index_count = u32(mb.indices.size());
            p.texture = mk.texture;
            p.flags = mk.flags;
            p.alpha_ref = mb.alpha_ref;
            if ((mk.flags & scene::kUnlit) == 0) {
                p.material.valid = true;
                p.material.ambient[0] = p.material.ambient[1] = p.material.ambient[2] = 0.35f;
                p.material.diffuse[0] = p.material.diffuse[1] = p.material.diffuse[2] = 1.15f;
            }
            mesh.indices.insert(mesh.indices.end(), mb.indices.begin(), mb.indices.end());
            mesh.primitives.push_back(p);
            ++scenery_primitives;
        }
        if (!mesh.primitives.empty()) out.scenery.meshes.push_back(std::move(mesh));
    }
    scenery_sectors.clear();
    for (scene::Mesh& bm : blended_scenery_meshes) {
        bm.node = next_scenery_node++;
        scenery_primitives += bm.primitives.size();
        out.scenery.meshes.push_back(std::move(bm));
    }
    blended_scenery_meshes.clear();

    build_col_runway(raw_col_tris, out.road, name);
    raw_col_tris.clear();
    raw_col_tris.shrink_to_fit();

    if (out.road.triangles.empty())
        throw FormatError("glTF course '" + name + "' has no collision road (name road meshes COL_ASPHALT, COL_GRASS, etc.)");
    if (out.scenery.meshes.empty())
        throw FormatError("glTF course '" + name + "' has no visual scenery meshes");

    out.scenery.compute_bounds();
    if (out.sky.meshes.empty()) out.sky = make_procedural_sky(def, name);
    else out.sky.compute_bounds();

    // Build Runway KD-tree + triangle cell index
    out.road.version = 4;
    build_runway_tree(out.road);
    out.road.index_triangles();

    // Build wall chains and index per triangle for sim::Walls
    append_wall_chains(wall_tris, out.road.wall_vertices);
    index_walls_per_triangle(out.road);

    auto road_y = [&](float x, float z, float fallback_y) {
        float y = fallback_y;
        return out.road.height_at(x, z, fallback_y + 10.0f, y) || out.road.height_at(x, z, 1e30f, y) ? y : fallback_y;
    };

    // Sort checkpoints (CP_0..N) and grid places (START_0..5) before optional dense CP synthesis.
    std::sort(cp_markers.begin(), cp_markers.end(), [](const CpMarker& a, const CpMarker& b) { return a.index < b.index; });
    std::sort(grid_markers.begin(), grid_markers.end(), [](const GridMarker& a, const GridMarker& b) { return a.index < b.index; });

    // Sparse checkpoints (< 16 CP_*, e.g. Assetto Corsa tracks that only export 3 AC_TIME_* sector gates)
    // collapse the lap into chords, breaking course_distance, lap/sector counting, and AI monotonicity.
    // When an AI driving line is available (embedded AI_LINE* or external ai_line.csv), synthesize dense
    // checkpoints every ~65 m around 100% of the loop, anchored to CP_0 / START_0.
    constexpr size_t kMinDenseCheckpoints = 16;
    if (cp_markers.size() < kMinDenseCheckpoints) {
        std::vector<AiSample> raw_ai;
        if (ai_mesh_samples.size() >= 4) {
            raw_ai = ai_mesh_samples;
        } else if (ai_markers.size() >= 4) {
            std::sort(ai_markers.begin(), ai_markers.end(), [](const AiMarker& a, const AiMarker& b) { return a.index < b.index; });
            raw_ai.reserve(ai_markers.size());
            for (const AiMarker& m : ai_markers) raw_ai.push_back(m.sample);
        } else if (!def.ai_line_path.empty()) {
            if (const std::optional<Bytes> raw = gt3r::read_host_file(def.ai_line_path); raw && !AiData::looks_like(*raw)) {
                raw_ai = parse_ai_csv_samples(std::string_view(reinterpret_cast<const char*>(raw->data()), raw->size()));
            }
        }

        std::vector<AiSample> spline;
        spline.reserve(raw_ai.size());
        for (const AiSample& s : raw_ai) {
            if (!std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z)) continue;
            AiSample clean = s;
            clean.left_w = std::isfinite(s.left_w) ? std::clamp(s.left_w, 0.0f, 30.0f) : 3.5f;
            clean.right_w = std::isfinite(s.right_w) ? std::clamp(s.right_w, 0.0f, 30.0f) : 3.5f;
            if (!spline.empty()) {
                const float dx = clean.x - spline.back().x, dz = clean.z - spline.back().z;
                if (dx * dx + dz * dz < 0.25f * 0.25f) continue;
            }
            spline.push_back(clean);
        }
        while (spline.size() >= 2) {
            const float dx = spline.front().x - spline.back().x, dz = spline.front().z - spline.back().z;
            if (dx * dx + dz * dz < 0.5f * 0.5f) spline.pop_back();
            else break;
        }

        if (spline.size() >= 4) {
            auto nearest_xz = [&](const Vec3& p) -> size_t {
                size_t best = 0;
                float best_d2 = 1e30f;
                for (size_t i = 0; i < spline.size(); ++i) {
                    const float dx = spline[i].x - p.x, dz = spline[i].z - p.z;
                    const float d2 = dx * dx + dz * dz;
                    if (d2 < best_d2) best_d2 = d2, best = i;
                }
                return best;
            };

            // Anchor index 0 to the real start/finish gate CP_0 (or START_0) and align forward direction.
            if (!cp_markers.empty()) {
                const size_t i0 = nearest_xz(cp_markers[0].middle);
                if (i0 > 0) std::rotate(spline.begin(), spline.begin() + std::ptrdiff_t(i0), spline.end());
                bool reverse = false;
                bool oriented = false;
                if (cp_markers.size() >= 3) {
                    const size_t i1 = nearest_xz(cp_markers[1].middle);
                    const size_t i2 = nearest_xz(cp_markers[2].middle);
                    if (i1 > 0 && i2 > 0 && i1 != i2) {
                        reverse = (i1 > i2);
                        oriented = true;
                    }
                }
                if (!oriented && !grid_markers.empty()) {
                    const float fx = std::sin(grid_markers[0].heading), fz = std::cos(grid_markers[0].heading);
                    const float dx = spline[1].x - spline[0].x, dz = spline[1].z - spline[0].z;
                    if (dx * fx + dz * fz < 0.0f) reverse = true;
                }
                if (reverse) {
                    std::reverse(spline.begin() + 1, spline.end());
                    for (AiSample& s : spline) std::swap(s.left_w, s.right_w);
                }
            } else if (!grid_markers.empty()) {
                const size_t i0 = nearest_xz(grid_markers[0].pos);
                if (i0 > 0) std::rotate(spline.begin(), spline.begin() + std::ptrdiff_t(i0), spline.end());
                const float fx = std::sin(grid_markers[0].heading), fz = std::cos(grid_markers[0].heading);
                const float dx = spline[1].x - spline[0].x, dz = spline[1].z - spline[0].z;
                if (dx * fx + dz * fz < 0.0f) {
                    std::reverse(spline.begin() + 1, spline.end());
                    for (AiSample& s : spline) std::swap(s.left_w, s.right_w);
                }
            }

            const size_t n = spline.size();
            std::vector<float> cum(n + 1, 0.0f);
            for (size_t i = 0; i < n; ++i) {
                const AiSample& a = spline[i];
                const AiSample& b = spline[(i + 1) % n];
                const float dx = b.x - a.x, dy = b.y - a.y, dz = b.z - a.z;
                cum[i + 1] = cum[i] + std::sqrt(dx * dx + dy * dy + dz * dz);
            }
            const float total_len = cum[n];
            if (total_len >= 50.0f) {
                constexpr float kTargetSpacingM = 65.0f;
                constexpr float kMinSubdivSpanM = 4.0f;
                constexpr float kMaxTurnCos = 0.90f; // ~25.8 deg max turn between consecutive gates
                constexpr size_t kMaxDenseCheckpoints = 1024;
                constexpr int kMaxSubdivRounds = 6;

                auto eval_spline = [&](float d, float& lw, float& rw) -> Vec3 {
                    d = std::fmod(d, total_len);
                    if (d < 0.0f) d += total_len;
                    auto it = std::upper_bound(cum.begin(), cum.end() - 1, d);
                    const size_t i = (it == cum.begin()) ? 0 : size_t((it - cum.begin()) - 1);
                    const AiSample& a = spline[i];
                    const AiSample& b = spline[(i + 1) % n];
                    const float seg = cum[i + 1] - cum[i];
                    const float t = seg > 1e-4f ? std::clamp((d - cum[i]) / seg, 0.0f, 1.0f) : 0.0f;
                    lw = a.left_w + (b.left_w - a.left_w) * t;
                    rw = a.right_w + (b.right_w - a.right_w) * t;
                    return {a.x + (b.x - a.x) * t, a.y + (b.y - a.y) * t, a.z + (b.z - a.z) * t};
                };

                // Exact XZ half-space check matching RoadGround::quad_place().
                auto point_in_quad_xz = [](float px, float pz, const Vec3& aa, const Vec3& bb, const Vec3& cc, const Vec3& dd) -> bool {
                    const float acx = cc.x - aa.x, acz = cc.z - aa.z;
                    const float dbx = bb.x - dd.x, dbz = bb.z - dd.z;
                    if (acx == 0.0f && acz == 0.0f && dbx == 0.0f && dbz == 0.0f) return false;
                    const float apx = px - aa.x, apz = pz - aa.z;
                    if (apz * acx - apx * acz > 0.0f) return false;
                    const float abx = bb.x - aa.x, abz = bb.z - aa.z;
                    if (apz * abx - apx * abz < 0.0f) return false;
                    const float dpx = px - dd.x, dpz = pz - dd.z;
                    if (dpz * dbx - dpx * dbz > 0.0f) return false;
                    const float dcx = cc.x - dd.x, dcz = cc.z - dd.z;
                    if (dpz * dcx - dpx * dcz < 0.0f) return false;
                    return true;
                };

                auto build_gates = [&](const std::vector<float>& dists) -> std::vector<CpMarker> {
                    const size_t m = dists.size();
                    std::vector<CpMarker> gates(m);
                    std::vector<float> left_ws(m, 25.0f), right_ws(m, 25.0f);
                    for (size_t ci = 0; ci < m; ++ci) {
                        const float d = dists[ci];
                        float lw = 3.5f, rw = 3.5f, tmp1 = 0.0f, tmp2 = 0.0f;
                        const Vec3 mid = eval_spline(d, lw, rw);
                        const Vec3 p_prev = eval_spline(d - 2.0f, tmp1, tmp2);
                        const Vec3 p_next = eval_spline(d + 2.0f, tmp1, tmp2);
                        float fx = p_next.x - p_prev.x, fz = p_next.z - p_prev.z;
                        float fl = std::hypot(fx, fz);
                        if (fl < 1e-4f) {
                            const Vec3 p_fwd = eval_spline(d + 0.5f, tmp1, tmp2);
                            fx = p_fwd.x - mid.x, fz = p_fwd.z - mid.z;
                            fl = std::hypot(fx, fz);
                        }
                        if (fl > 1e-4f) fx /= fl, fz /= fl;
                        else fx = 0.0f, fz = 1.0f;
                        const float rx = -fz, rz = fx;
                        const float base_w = std::max(25.0f, std::max(lw, rw) + 8.0f);
                        left_ws[ci] = base_w;
                        right_ws[ci] = base_w;
                        CpMarker& cp = gates[ci];
                        cp.index = int(ci);
                        cp.middle = mid;
                        cp.right_axis = {rx, 0.0f, rz};
                        cp.has_ends = true;
                    }
                    // Clamp inner gate widths on tight curves so consecutive gates never cross into bowtie quads.
                    for (size_t i = 0; i < m; ++i) {
                        const size_t j = (i + 1) % m;
                        const CpMarker& a = gates[i];
                        const CpMarker& b = gates[j];
                        const float dx = b.middle.x - a.middle.x, dz = b.middle.z - a.middle.z;
                        const float det = a.right_axis.x * b.right_axis.z - a.right_axis.z * b.right_axis.x;
                        if (std::fabs(det) > 1e-4f) {
                            const float s_a = (dx * b.right_axis.z - dz * b.right_axis.x) / det;
                            const float s_b = (dx * a.right_axis.z - dz * a.right_axis.x) / det;
                            if (s_a > 0.0f && s_b > 0.0f) {
                                right_ws[i] = std::min(right_ws[i], std::max(2.0f, 0.85f * s_a));
                                right_ws[j] = std::min(right_ws[j], std::max(2.0f, 0.85f * s_b));
                            } else if (s_a < 0.0f && s_b < 0.0f) {
                                left_ws[i] = std::min(left_ws[i], std::max(2.0f, 0.85f * (-s_a)));
                                left_ws[j] = std::min(left_ws[j], std::max(2.0f, 0.85f * (-s_b)));
                            }
                        }
                    }
                    for (size_t i = 0; i < m; ++i) {
                        CpMarker& cp = gates[i];
                        const float rx = cp.right_axis.x, rz = cp.right_axis.z;
                        cp.left = {cp.middle.x - rx * left_ws[i], cp.middle.y, cp.middle.z - rz * left_ws[i]};
                        cp.right = {cp.middle.x + rx * right_ws[i], cp.middle.y, cp.middle.z + rz * right_ws[i]};
                        cp.half_width = 0.5f * (left_ws[i] + right_ws[i]);
                    }
                    return gates;
                };

                const size_t orig_cp_count = cp_markers.size();
                const size_t desired = size_t(std::lround(total_len / kTargetSpacingM));
                const size_t initial_count = std::min(n, std::clamp<size_t>(desired, kMinDenseCheckpoints, 512));
                const float initial_step = total_len / float(initial_count);
                std::vector<float> dists;
                dists.reserve(initial_count);
                for (size_t ci = 0; ci < initial_count; ++ci) dists.push_back(float(ci) * initial_step);

                std::vector<CpMarker> synth = build_gates(dists);
                for (int round = 0; round < kMaxSubdivRounds && dists.size() < kMaxDenseCheckpoints; ++round) {
                    std::vector<float> next_dists;
                    next_dists.reserve(dists.size() + 64);
                    bool added = false;
                    const size_t m = dists.size();
                    for (size_t i = 0; i < m; ++i) {
                        const float d0 = dists[i];
                        const float d1 = (i + 1 < m) ? dists[i + 1] : total_len;
                        next_dists.push_back(d0);
                        const float span = d1 - d0;
                        if (span <= kMinSubdivSpanM || next_dists.size() + (m - 1 - i) >= kMaxDenseCheckpoints) continue;

                        const CpMarker& a = synth[i];
                        const CpMarker& b = synth[(i + 1) % m];
                        bool need_split = false;

                        const float axis_dot = a.right_axis.x * b.right_axis.x + a.right_axis.z * b.right_axis.z;
                        if (axis_dot < kMaxTurnCos) need_split = true;

                        if (!need_split) {
                            const float chx = b.middle.x - a.middle.x, chz = b.middle.z - a.middle.z;
                            const float a_fwd = a.right_axis.z * chx - a.right_axis.x * chz;
                            const float b_fwd = b.right_axis.z * chx - b.right_axis.x * chz;
                            if (a_fwd <= 0.0f || b_fwd <= 0.0f) need_split = true;
                        }

                        if (!need_split) {
                            auto covered = [&](float px, float pz) -> bool {
                                return point_in_quad_xz(px, pz, a.left, b.left, a.middle, b.middle) ||
                                       point_in_quad_xz(px, pz, a.middle, b.middle, a.right, b.right);
                            };
                            float lw = 0.0f, rw = 0.0f;
                            const Vec3 mid_pt = eval_spline(0.5f * (d0 + d1), lw, rw);
                            if (!covered(mid_pt.x, mid_pt.z)) {
                                need_split = true;
                            } else {
                                auto it0 = std::lower_bound(cum.begin(), cum.end() - 1, d0);
                                auto it1 = std::upper_bound(cum.begin(), cum.end() - 1, d1);
                                for (auto it = it0; it != it1; ++it) {
                                    const size_t si = size_t(it - cum.begin());
                                    if (!covered(spline[si].x, spline[si].z)) {
                                        need_split = true;
                                        break;
                                    }
                                }
                            }
                        }

                        if (need_split) {
                            next_dists.push_back(0.5f * (d0 + d1));
                            added = true;
                        }
                    }
                    if (!added) break;
                    dists = std::move(next_dists);
                    synth = build_gates(dists);
                }

                cp_markers = std::move(synth);
                LOG_INFO("glTF course %s: synthesized %zu adaptive checkpoints (~%.0f m avg, %.0f m lap) from AI line (GLB had %zu)",
                         name.c_str(), cp_markers.size(), double(total_len / float(cp_markers.size())), double(total_len), orig_cp_count);
            }
        }
    }

    if (cp_markers.size() < 3)
        throw FormatError("glTF course '" + name + "' needs at least 3 checkpoints (CP_0, CP_1, CP_2, ...)");

    float total_dist = 0.0f;
    for (size_t i = 0; i < cp_markers.size(); ++i) {
        const CpMarker& cur = cp_markers[i];
        const CpMarker& nxt = cp_markers[(i + 1) % cp_markers.size()];
        Vec3 left = cur.left, right = cur.right, mid = cur.middle;
        // Direction along track from cur to nxt
        const float fx = nxt.middle.x - cur.middle.x, fz = nxt.middle.z - cur.middle.z;
        // up x (right - left) = (0,1,0) x (rx, 0, rz) = (rz, 0, -rx)
        const float rx = right.x - left.x, rz = right.z - left.z;
        if (rz * fx - rx * fz < 0.0f) std::swap(left, right);
        mid.y = road_y(mid.x, mid.z, mid.y);
        left.y = right.y = mid.y;

        Runway::Checkpoint cp;
        cp.left = left;
        cp.middle = mid;
        cp.right = right;
        cp.v = total_dist;
        out.road.checkpoints.push_back(cp);

        const float dx = nxt.middle.x - cur.middle.x, dy = nxt.middle.y - cur.middle.y, dz = nxt.middle.z - cur.middle.z;
        total_dist += std::sqrt(dx * dx + dy * dy + dz * dz);
    }
    out.road.length = total_dist;
    out.road.start_v = 0.0f;
    out.road.goal_v = 0.0f;
    index_checkpoints_per_cluster(out.road);

    // Optional AI driving line embedded in the .glb (AI_LINE mesh/polyline or AI_LINE_0..N empties).
    if (ai_mesh_samples.size() >= 4) {
        out.ai_data = AiData::from_samples(ai_mesh_samples, &out.road);
    } else if (ai_markers.size() >= 4) {
        std::sort(ai_markers.begin(), ai_markers.end(), [](const AiMarker& a, const AiMarker& b) { return a.index < b.index; });
        std::vector<AiSample> samples;
        samples.reserve(ai_markers.size());
        for (const AiMarker& m : ai_markers) samples.push_back(m.sample);
        out.ai_data = AiData::from_samples(samples, &out.road);
    }

    // Start grid places (START_0..5, sorted above), or synthesize 6 slots along CP_0 -> CP_1 if omitted.
    if (!grid_markers.empty()) {
        for (const GridMarker& gm : grid_markers) {
            Vec3 p = gm.pos;
            p.y = road_y(p.x, p.z, p.y);
            out.road.grid.push_back({p, gm.heading});
        }
    } else {
        const Runway::Checkpoint& c0 = out.road.checkpoints[0];
        const Runway::Checkpoint& c1 = out.road.checkpoints[1];
        float fx = c1.middle.x - c0.middle.x, fz = c1.middle.z - c0.middle.z;
        const float fl = std::sqrt(fx * fx + fz * fz);
        if (fl > 1e-4f) fx /= fl, fz /= fl;
        else fx = 0.0f, fz = 1.0f;
        const float rx = -fz, rz = fx;
        const float heading = std::atan2(fx, fz);
        for (int i = 0; i < 6; ++i) {
            const float back = 6.0f + float(i) * 8.0f;
            const float side = (i % 2 == 0) ? -2.0f : 2.0f;
            Vec3 p{c0.middle.x - fx * back + rx * side, c0.middle.y, c0.middle.z - fz * back + rz * side};
            p.y = road_y(p.x, p.z, p.y);
            out.road.grid.push_back({p, heading});
        }
    }

    out.env0 = make_synthetic_env0(def);
    out.env = gt3r::race::SunParams::from_env0(out.env0);

    LOG_INFO("glTF course %s: %zu scenery meshes (%zu prims from %zu nodes), %zu textures, %zu road verts, %zu road tris, %zu wall verts, %zu checkpoints, %zu grid slots, length %.0f m",
             name.c_str(), out.scenery.meshes.size(), scenery_primitives, scenery_source_nodes,
             out.scenery.textures.size(), out.road.vertices.size(), out.road.triangles.size(),
             out.road.wall_vertices.size(), out.road.checkpoints.size(), out.road.grid.size(), out.road.length);
    return out;
}

} // namespace gt4r::course
