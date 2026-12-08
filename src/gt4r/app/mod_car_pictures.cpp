#include "gt4r/app/mod_car_pictures.h"

#include "gt4r/app/app.h"
#include "gt4r/formats/db/mod_cars.h"

#include "base/file.h"
#include "base/log.h"
#include "formats/png_reader.h"

#include <algorithm>
#include <cmath>

namespace gt4r {

namespace {

struct CropRect {
    u32 x = 0, y = 0, w = 0, h = 0;
};

CropRect center_crop(u32 sw, u32 sh, u32 lw, u32 lh) {
    CropRect r{0, 0, sw, sh};
    const u64 lhs = u64(sw) * lh;
    const u64 rhs = u64(sh) * lw;
    if (lhs > rhs) {
        r.w = std::clamp<u32>(u32(std::lround(double(sh) * double(lw) / double(lh))), 1u, sw);
        r.x = (sw - r.w) / 2;
    } else if (lhs < rhs) {
        r.h = std::clamp<u32>(u32(std::lround(double(sw) * double(lh) / double(lw))), 1u, sh);
        r.y = (sh - r.h) / 2;
    }
    return r;
}

void box_downsample(const gt3r::PngImage& from, const CropRect& src, gt3r::Tex1::Image& out) {
    for (u32 y = 0; y < out.height; ++y) {
        const u32 y0 = u32(u64(y) * src.h / out.height);
        const u32 y1 = std::max(y0 + 1, u32(u64(y + 1) * src.h / out.height));
        for (u32 x = 0; x < out.width; ++x) {
            const u32 x0 = u32(u64(x) * src.w / out.width);
            const u32 x1 = std::max(x0 + 1, u32(u64(x + 1) * src.w / out.width));
            u32 sum[4] = {0, 0, 0, 0}, n = 0;
            for (u32 sy = y0; sy < y1 && sy < src.h; ++sy)
                for (u32 sx = x0; sx < x1 && sx < src.w; ++sx, ++n) {
                    const u32 p = from.rgba[size_t(src.y + sy) * from.width + (src.x + sx)];
                    for (int c = 0; c < 4; ++c) sum[c] += (p >> (8 * c)) & 0xFF;
                }
            u32 v = 0;
            for (int c = 0; c < 4; ++c) v |= (n ? (sum[c] + n / 2) / n : 0) << (8 * c);
            out.rgba[size_t(y) * out.width + x] = v;
        }
    }
}

// Preserves crisp resolution up to the slot ceiling without upscaling or distorting aspect ratio,
// keeping `original_width` / `original_height` equal to `stand_in`'s layout size for menus and `picture_shape.h`.
gt3r::Tex1::Image crop_and_fit(const gt3r::PngImage& from, const gt3r::Tex1::Image& stand_in) {
    const u32 lw = stand_in.layout_width(), lh = stand_in.layout_height();
    const CropRect src = center_crop(from.width, from.height, lw, lh);
    constexpr u32 kMaxScale = 8, kMaxDim = 1024;
    const u32 max_w = std::min(kMaxDim, std::max(lw * kMaxScale, stand_in.width));
    const u32 max_h = std::min(kMaxDim, std::max(lh * kMaxScale, stand_in.height));
    u32 w = src.w, h = src.h;
    if (w > max_w || h > max_h) {
        const double scale = std::min(double(max_w) / double(src.w), double(max_h) / double(src.h));
        w = std::max<u32>(1u, u32(std::lround(double(src.w) * scale)));
        h = std::max<u32>(1u, u32(std::lround(double(src.h) * scale)));
    }
    gt3r::Tex1::Image out;
    out.width = w, out.height = h;
    out.original_width = lw, out.original_height = lh;
    out.rgba.resize(size_t(w) * h);
    if (w == src.w && h == src.h) {
        for (u32 y = 0; y < h; ++y)
            std::copy_n(from.rgba.data() + size_t(src.y + y) * from.width + src.x, w, out.rgba.data() + size_t(y) * w);
    } else {
        box_downsample(from, src, out);
    }
    return out;
}

} // namespace

std::optional<gt3r::Tex1::Image> mod_car_picture(App& app, const std::string& path,
                                                 const std::function<std::optional<gt3r::Tex1::Image>(const std::string&)>& disc) {
    db::SpecDb* sdb = path.find("piece/") == std::string::npos && path.find("gtauto/logo/") == std::string::npos ? nullptr : app.db();
    if (!sdb) return std::nullopt;
    const std::optional<db::ModPicture> p = sdb->mod_picture(path);
    if (!p) return std::nullopt;
    std::optional<gt3r::Tex1::Image> stand_in = p->disc.empty() ? std::nullopt : disc(p->disc);
    if (!p->png.empty()) try {
            const std::optional<Bytes> file = gt3r::read_host_file(p->png);
            if (!file) throw FormatError("not read");
            gt3r::PngImage png = gt3r::decode_png(*file, 2048);
            if (png.width && png.height) {
                if (stand_in && stand_in->layout_width() && stand_in->layout_height())
                    return crop_and_fit(png, *stand_in);
                gt3r::Tex1::Image out;
                out.width = png.width, out.height = png.height;
                out.rgba = std::move(png.rgba);
                return out;
            }
        } catch (const std::exception& e) {
            LOG_WARN("Mod car picture %s: %s", p->png.c_str(), e.what());
        }
    return stand_in;
}

} // namespace gt4r
