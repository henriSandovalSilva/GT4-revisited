#include "gt4r/formats/course/ai_line.h"

#include "gt4r/formats/course/runway.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstddef>
#include <cstdlib>
#include <cstring>
#include <limits>
#include <numbers>
#include <string>

namespace gt4r::course {

namespace {

float rdf(ByteSpan d, size_t o) {
    const u32 v = rd32(d, o);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

constexpr size_t kTable = 32 * 4;

void need(ByteSpan d, u64 off, u64 bytes, const char* what) {
    if (off > d.size() || d.size() - off < bytes) throw FormatError(std::string("AI file: ") + what + " out of range");
}

// "ADLN": +0x0C size, +0x14 line count, +0x18 the offset of its table of line offsets. A line: a 0x40-byte header (u32
// count), then count points of 0x40 bytes.
void parse_floats(ByteSpan s, AiData& out) {
    need(s, 0, 0x1C, "header");
    const u32 n = rd32(s, 0x14), table = rd32(s, 0x18);
    need(s, table, u64(n) * 4, "line table");
    for (u32 li = 0; li < n && li < AiData::kLines; ++li) {
        const u32 off = rd32(s, table + 4 * li);
        if (!off) continue;
        need(s, off, 0x40, "line");
        const u32 count = rd32(s, off);
        need(s, u64(off) + 0x40, u64(count) * 0x40, "line points");
        auto& line = out.lines[li];
        for (u32 k = 0; k < count; ++k) {
            const size_t p = off + 0x40 + size_t(k) * 0x40;
            AiLinePoint pt;
            pt.kind = s[p], pt.brake_adjust = s8(s[p + 1]), pt.speed_adjust = s8(s[p + 2]);
            pt.x = rdf(s, p + 4), pt.y = rdf(s, p + 8);
            pt.segment = rd16(s, p + 0x10);
            pt.radius = rdf(s, p + 0x18);
            pt.heading = rdf(s, p + 0x24);
            line.push_back(pt);
        }
    }
}

// The older layout: +0x00 size, +0x04 version 8, +0x08 eight line offsets (u32 count, then 0x28-byte points: the kind
// and the two adjustments in the first word's low bytes, x and y in 1/4096 m, the segment, the radius in 1/4096 m, the
// heading in the low half of the last word in 1/4096 turn).
void parse_fixed(ByteSpan s, AiData& out) {
    need(s, 0, 0x28, "header");
    for (int li = 0; li < AiData::kLines; ++li) {
        const u32 off = rd32(s, 0x08 + 4 * size_t(li));
        if (!off) continue;
        need(s, off, 4, "line");
        const u32 count = rd32(s, off);
        need(s, u64(off) + 4, u64(count) * 0x28, "line points");
        auto& line = out.lines[size_t(li)];
        for (u32 k = 0; k < count; ++k) {
            const size_t p = off + 4 + size_t(k) * 0x28;
            AiLinePoint pt;
            pt.kind = s[p], pt.brake_adjust = s8(s[p + 1]), pt.speed_adjust = s8(s[p + 2]);
            pt.x = float(s32(rd32(s, p + 4))) / 4096.0f, pt.y = float(s32(rd32(s, p + 8))) / 4096.0f;
            pt.segment = u16(rd32(s, p + 0x10));
            pt.radius = float(s32(rd32(s, p + 0x18))) / 4096.0f;
            pt.heading = float(s16(rd32(s, p + 0x24) & 0xFFFF)) * float(2 * std::numbers::pi / 4096.0);
            line.push_back(pt);
        }
    }
}

} // namespace

bool AiData::looks_like(ByteSpan d) {
    if (d.size() < kTable + 4 || rd32(d, 0) != 0 || rd32(d, 4) != kTable) return false;
    return true;
}

AiData AiData::parse(ByteSpan d) {
    if (!looks_like(d)) throw FormatError("not a drivers' file");
    AiData out;
    auto section = [&](int slot) -> ByteSpan {
        const u32 off = rd32(d, 4 * size_t(slot));
        if (!off) return {};
        u32 end = u32(d.size());
        for (int k = 0; k < 32; ++k) {
            const u32 o = rd32(d, 4 * size_t(k));
            if (o > off && o < end) end = o;
        }
        need(d, off, end - off, "section");
        return d.subspan(off, end - off);
    };
    const ByteSpan lines = section(1);
    if (lines.size() >= 4 && gt3r::has_magic(lines, "ADLN")) {
        out.format = Format::Floats;
        parse_floats(lines, out);
    } else if (lines.size() >= 0x28) {
        out.format = Format::Fixed;
        parse_fixed(lines, out);
    }
    for (int c = 0; c < kClasses; ++c) {
        const ByteSpan s = section(2 + c);
        if (s.empty()) continue;
        Set set{};
        std::memcpy(set.data(), s.data(), std::min(s.size(), kSetSize));
        out.sets[size_t(c)] = set;
    }
    return out;
}

namespace {

struct Vec2 {
    float x = 0, y = 0;
};

float dist_xz(const AiSample& a, const AiSample& b) {
    return std::hypot(b.x - a.x, b.z - a.z);
}

// Projects a world-space point (x, z) onto a Runway's checkpoints (matching RoadGround::distance_along),
// returning course distance in [0, road.length) if found.
std::optional<float> checkpoint_distance(const Runway& r, float x, float z) {
    const int n = int(r.checkpoints.size());
    if (n < 3 || r.length <= 0.0f) return std::nullopt;
    auto past = [&](int i, float& side) {
        const Runway::Checkpoint& c = r.checkpoints[size_t(i)];
        float lx = c.right.x - c.left.x, lz = c.right.z - c.left.z;
        const float len = std::hypot(lx, lz);
        if (len < 1e-6f) return 0.0f;
        lx /= len, lz /= len;
        const float fx = lz, fz = -lx;
        side = (x - c.middle.x) * lx + (z - c.middle.z) * lz;
        return (x - c.middle.x) * fx + (z - c.middle.z) * fz;
    };
    float best = std::numeric_limits<float>::max();
    float out_v = 0.0f;
    bool found = false;
    for (int i = 0; i < n; ++i) {
        const int j = (i + 1) % n;
        float side_i = 0.0f, side_j = 0.0f;
        const float a = past(i, side_i), b = past(j, side_j);
        if (a < 0.0f || b >= 0.0f) continue;
        const float denom = a - b;
        if (denom <= 1e-6f) continue;
        const float t = a / denom;
        const float off = std::fabs(side_i + (side_j - side_i) * t);
        if (off >= best) continue;
        const Runway::Checkpoint &c = r.checkpoints[size_t(i)], &d = r.checkpoints[size_t(j)];
        float vj = d.v;
        if (vj < c.v) vj += r.length;
        best = off;
        out_v = c.v + (vj - c.v) * t;
        if (out_v >= r.length) out_v -= r.length;
        if (out_v < 0.0f) out_v += r.length;
        found = true;
    }
    return found ? std::optional<float>(out_v) : std::nullopt;
}

// Converts a closed loop of simulation-frame 2D points (x_sim = X_world, y_sim = -Z_world)
// into GT4 AiLinePoints (file frame: pt.x = -x_sim, pt.y = -y_sim, pt.heading = atan2(Tx, -Ty)).
// Uses the exact chord-tangent circle radius r = L^2 / (2 * lat) so CourseLines::place()
// passes through p[i+1] without 2*pi wraparound and Field::corner_speed() gets smooth curvature.
std::vector<AiLinePoint> build_line_points(const std::vector<Vec2>& sim_pts) {
    const size_t n = sim_pts.size();
    if (n < 4) return {};

    // Central-difference unit tangents in sim 2D frame.
    std::vector<Vec2> tangents(n);
    for (size_t i = 0; i < n; ++i) {
        const Vec2& prev = sim_pts[(i + n - 1) % n];
        const Vec2& next = sim_pts[(i + 1) % n];
        float tx = next.x - prev.x, ty = next.y - prev.y;
        float len = std::hypot(tx, ty);
        if (len < 1e-4f) {
            tx = next.x - sim_pts[i].x, ty = next.y - sim_pts[i].y;
            len = std::hypot(tx, ty);
        }
        if (len > 1e-4f) tangents[i] = {tx / len, ty / len};
        else tangents[i] = {0.0f, 1.0f};
    }

    constexpr float kStraightRadius = 500.0f;
    constexpr float kMinRadius = 6.0f;

    std::vector<AiLinePoint> out;
    out.reserve(n);
    for (size_t i = 0; i < n; ++i) {
        const Vec2& a = sim_pts[i];
        const Vec2& b = sim_pts[(i + 1) % n];
        Vec2 t = tangents[i];
        const float cx = b.x - a.x, cy = b.y - a.y;
        const float l2 = cx * cx + cy * cy;
        const float l = std::sqrt(l2);
        float along = cx * t.x + cy * t.y;
        float lat = cx * (-t.y) + cy * t.x; // + = turning left (CCW in sim 2D)
        if (along <= 0.1f && l > 1e-4f) {
            t = {cx / l, cy / l};
            along = l;
            lat = 0.0f;
        }

        AiLinePoint pt;
        pt.x = -a.x;
        pt.y = -a.y;
        pt.heading = std::atan2(t.x, -t.y);
        if (along > 0.1f && std::fabs(lat) > 1e-4f) {
            float r = l2 / (2.0f * lat);
            if (std::fabs(r) <= kStraightRadius) {
                // Guarantee |r| > L so CourseLines::place() never wraps atan2 by 2*pi on sharp corners.
                const float min_r = std::max(kMinRadius, 1.05f * l);
                if (std::fabs(r) < min_r) r = std::copysign(min_r, r);
                pt.kind = 1; // CourseLines::prepare maps radius > 0 -> 1 (left), radius < 0 -> 2 (right)
                pt.radius = r;
            }
        }
        out.push_back(pt);
    }
    return out;
}

std::string_view trim_sv(std::string_view s) {
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.front()))) s.remove_prefix(1);
    while (!s.empty() && std::isspace(static_cast<unsigned char>(s.back()))) s.remove_suffix(1);
    return s;
}

bool parse_csv_float(std::string_view token, float& out) {
    const std::string t(trim_sv(token));
    if (t.empty()) return false;
    char* end = nullptr;
    const double v = std::strtod(t.c_str(), &end);
    if (!end || *end != '\0' || !std::isfinite(v)) return false;
    out = float(v);
    return true;
}

} // namespace

std::optional<AiData> AiData::from_samples(std::span<const AiSample> samples, const Runway* road) {
    std::vector<AiSample> pts;
    pts.reserve(samples.size());
    for (const AiSample& s : samples) {
        if (!std::isfinite(s.x) || !std::isfinite(s.y) || !std::isfinite(s.z)) continue;
        AiSample clean = s;
        clean.left_w = std::isfinite(s.left_w) ? std::clamp(s.left_w, 0.0f, 30.0f) : 3.5f;
        clean.right_w = std::isfinite(s.right_w) ? std::clamp(s.right_w, 0.0f, 30.0f) : 3.5f;
        clean.speed_mps = std::isfinite(s.speed_mps) && s.speed_mps > 0.0f ? s.speed_mps : 0.0f;
        if (!pts.empty() && dist_xz(pts.back(), clean) < 0.25f) continue;
        pts.push_back(clean);
    }
    while (pts.size() >= 2 && dist_xz(pts.front(), pts.back()) < 0.5f) pts.pop_back();
    if (pts.size() < 4) return std::nullopt;

    // If the Runway is available, orient and rotate the loop so it starts just past CP_0
    // with strictly increasing course distance (required by CourseLines::prepare and ::place).
    if (road && road->checkpoints.size() >= 3 && road->length > 10.0f) {
        const float lap = road->length;
        auto compute_vs = [&]() {
            std::vector<std::optional<float>> vs(pts.size());
            for (size_t i = 0; i < pts.size(); ++i) vs[i] = checkpoint_distance(*road, pts[i].x, pts[i].z);
            return vs;
        };
        std::vector<std::optional<float>> vs = compute_vs();
        int fwd_votes = 0, rev_votes = 0;
        for (size_t i = 0; i < pts.size(); ++i) {
            const auto& va = vs[i];
            const auto& vb = vs[(i + 1) % pts.size()];
            if (!va || !vb) continue;
            float dv = *vb - *va;
            if (dv > lap * 0.5f) dv -= lap;
            else if (dv < -lap * 0.5f) dv += lap;
            if (dv > 0.05f) ++fwd_votes;
            else if (dv < -0.05f) ++rev_votes;
        }
        if (rev_votes > fwd_votes) {
            std::reverse(pts.begin(), pts.end());
            for (AiSample& p : pts) std::swap(p.left_w, p.right_w);
            vs = compute_vs();
        }
        // Pick the point with the smallest course distance >= 0.5 m (CourseLines::prepare requires dist > 0).
        size_t start_idx = 0;
        float best_v = std::numeric_limits<float>::max();
        for (size_t i = 0; i < pts.size(); ++i) {
            if (vs[i] && *vs[i] >= 0.5f && *vs[i] < best_v) {
                best_v = *vs[i];
                start_idx = i;
            }
        }
        if (best_v == std::numeric_limits<float>::max()) {
            for (size_t i = 0; i < pts.size(); ++i) {
                if (vs[i] && *vs[i] > 0.0f && *vs[i] < best_v) {
                    best_v = *vs[i];
                    start_idx = i;
                }
            }
        }
        if (start_idx > 0 && start_idx < pts.size()) {
            std::rotate(pts.begin(), pts.begin() + std::ptrdiff_t(start_idx), pts.end());
            std::rotate(vs.begin(), vs.begin() + std::ptrdiff_t(start_idx), vs.end());
        }
        // Keep only points with strictly increasing course distance along the lap.
        std::vector<AiSample> mono;
        mono.reserve(pts.size());
        float last_v = 0.0f;
        for (size_t i = 0; i < pts.size(); ++i) {
            if (!vs[i]) continue;
            const float v = *vs[i];
            if (v <= last_v + 0.25f || v >= lap - 0.25f) continue;
            mono.push_back(pts[i]);
            last_v = v;
        }
        if (mono.size() >= 4) pts = std::move(mono);
    }

    // Thin dense polylines (e.g. 2-4 m AC fast_lane.ai) on straights to ~10 m spacing while keeping
    // finer spacing in turns, preventing micro-jitter from causing false braking/throttle oscillation.
    if (pts.size() > 16) {
        constexpr float kStraightSpacing = 10.0f;
        constexpr float kCornerSpacing = 4.0f;
        constexpr float kTurnCosThreshold = 0.9945f; // ~6 degrees
        std::vector<AiSample> thinned;
        thinned.reserve(pts.size());
        thinned.push_back(pts[0]);
        for (size_t i = 1; i + 1 < pts.size(); ++i) {
            const float d = dist_xz(thinned.back(), pts[i]);
            if (d < kCornerSpacing) continue;
            if (d < kStraightSpacing) {
                const float ax = pts[i].x - thinned.back().x, az = pts[i].z - thinned.back().z;
                const float bx = pts[i + 1].x - pts[i].x, bz = pts[i + 1].z - pts[i].z;
                const float la = std::hypot(ax, az), lb = std::hypot(bx, bz);
                if (la > 1e-4f && lb > 1e-4f && (ax * bx + az * bz) / (la * lb) > kTurnCosThreshold) continue;
            }
            thinned.push_back(pts[i]);
        }
        if (dist_xz(thinned.back(), pts.back()) >= kCornerSpacing && dist_xz(pts.back(), thinned.front()) >= kCornerSpacing)
            thinned.push_back(pts.back());
        if (thinned.size() >= 4) pts = std::move(thinned);
    }

    const size_t n = pts.size();
    std::vector<Vec2> main_sim(n);
    for (size_t i = 0; i < n; ++i) main_sim[i] = {pts[i].x, -pts[i].z};

    AiData out;
    out.format = Format::Floats;
    out.lines[6] = build_line_points(main_sim); // CourseLines::kMain = 6
    if (out.lines[6].size() < 4) return std::nullopt;

    // Synthesize left (line 2) and right (line 1) passing lines safely inside left_w / right_w.
    std::vector<Vec2> left_sim(n), right_sim(n);
    float max_left_off = 0.0f, max_right_off = 0.0f;
    for (size_t i = 0; i < n; ++i) {
        const Vec2& prev = main_sim[(i + n - 1) % n];
        const Vec2& next = main_sim[(i + 1) % n];
        float tx = next.x - prev.x, ty = next.y - prev.y;
        const float len = std::hypot(tx, ty);
        if (len > 1e-4f) tx /= len, ty /= len;
        else tx = 0.0f, ty = 1.0f;
        const float lx = -ty, ly = tx; // left normal in sim 2D frame
        const float loff = std::clamp(pts[i].left_w - 1.8f, 0.0f, 3.2f);
        const float roff = std::clamp(pts[i].right_w - 1.8f, 0.0f, 3.2f);
        max_left_off = std::max(max_left_off, loff);
        max_right_off = std::max(max_right_off, roff);
        left_sim[i] = {main_sim[i].x + lx * loff, main_sim[i].y + ly * loff};
        right_sim[i] = {main_sim[i].x - lx * roff, main_sim[i].y - ly * roff};
    }
    if (max_left_off >= 0.5f) out.lines[2] = build_line_points(left_sim);
    if (max_right_off >= 0.5f) out.lines[1] = build_line_points(right_sim);

    return out;
}

std::optional<AiData> AiData::from_csv(std::string_view csv, const Runway* road) {
    // Strip UTF-8 BOM if present.
    if (csv.size() >= 3 && u8(csv[0]) == 0xEF && u8(csv[1]) == 0xBB && u8(csv[2]) == 0xBF) csv.remove_prefix(3);

    std::vector<AiSample> samples;
    bool first_data_line = true;
    size_t pos = 0;
    while (pos < csv.size()) {
        size_t end = csv.find('\n', pos);
        if (end == std::string_view::npos) end = csv.size();
        std::string_view line = trim_sv(csv.substr(pos, end - pos));
        pos = end + 1;
        if (line.empty() || line[0] == '#' || line[0] == ';') continue;

        // Skip optional header row (e.g. "x,y,z,left_w,right_w,speed_mps").
        if (first_data_line) {
            first_data_line = false;
            const unsigned char c = static_cast<unsigned char>(line[0]);
            if (std::isalpha(c)) continue;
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
                if (!parse_csv_float(tok, vals[col])) {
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
        if (!ok || col < 3) continue;
        samples.push_back({vals[0], vals[1], vals[2], vals[3], vals[4], vals[5]});
    }
    return from_samples(samples, road);
}

} // namespace gt4r::course
