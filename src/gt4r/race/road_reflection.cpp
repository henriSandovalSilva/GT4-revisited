#include "gt4r/race/road_reflection.h"

#include "base/log.h"
#include "render/gpu_context.h"
#include "render/gpu_model.h"
#include "scene/model.h"

#include <algorithm>
#include <cmath>
#include <cstring>

namespace gt4r::race {

namespace render = gt3r::render;
namespace scene = gt3r::scene;

namespace {

float rdf(ByteSpan d, size_t o) {
    u32 v = rd32(d, o);
    float f;
    std::memcpy(&f, &v, 4);
    return f;
}

constexpr u32 kQuadFlags = scene::kUnlit | scene::kNoDepthWrite | scene::kDoubleSided;

// Uniform block layouts matching engine/gt3r/src/render/shaders/model.{vert,frag} (std140)
// for running the 2D GS-bilinear blur passes in 1x MSAA without a depth buffer.
struct BlurVertexUniforms {
    float mvp[16];
    float model[16];
    float normal_mat[16];
    float view_z[4];
    float fog[4];
    float far_clip[4];
    float spin_axis[4];
    float spin_pivot[4];
};
struct BlurVertexLighting {
    float eye_dir[4];
    float light_dir[4][4];
    float light_diffuse[4][4];
    float light_specular[4][4];
    float light_ambient[4];
    float mat_ambient[4];
    float mat_diffuse[4];
    float mat_specular[4];
    float mat_emission[4];
    float env_rows[3][4];
    float env_c0[4];
    float env_c1[4];
    float env_pano[4];
    float vertex_color[4];
};
struct BlurFragmentUniforms {
    float light_dir[4];
    float camera_pos[4];
    float params[4];
    float flat_color[4];
    float fog_color[4];
    float fog_params[4];
    float tint[4];
    float view_row0[4];
    float view_row1[4];
    float grade[4];
    float light_ambient[4];
    float light_diffuse[4];
    float env_sky[4];
    float env_horizon[4];
    float env_ground[4];
    float light_specular[4];
    float mat_ambient[4];
    float mat_diffuse[4];
    float mat_specular[4];
    float mat_emission[4];
    float light2_dir[4];
    float light2_diffuse[4];
    float light2_specular[4];
    float light3_dir[4];
    float light3_diffuse[4];
    float light3_specular[4];
    float light4_dir[4];
    float light4_diffuse[4];
    float light4_specular[4];
    float grade2[4];
    float env_c0[4];
    float env_c1[4];
    float output[4];
    float wheel_blur[4];
    float wheel_steps[4];
    float uv_region[4];
    float picture[4];
};

std::unique_ptr<render::GpuModel> make_quad(render::GpuContext& ctx, const std::array<render::Vec3, 4>& pos,
                                            const std::array<std::array<float, 2>, 4>& uv, u32 color, u32 flags) {
    scene::Model m;
    scene::Mesh mesh;
    mesh.name = "quad";
    for (int i = 0; i < 4; ++i) {
        scene::Vertex v;
        v.pos[0] = pos[size_t(i)].x, v.pos[1] = pos[size_t(i)].y, v.pos[2] = pos[size_t(i)].z;
        v.normal[2] = 1;
        v.uv[0] = uv[size_t(i)][0], v.uv[1] = uv[size_t(i)][1];
        v.color = color;
        mesh.vertices.push_back(v);
    }
    mesh.indices = {0, 1, 2, 0, 2, 3};
    scene::Primitive p;
    p.index_count = 6;
    p.texture = -1;
    p.flags = flags;
    mesh.primitives.push_back(p);
    m.meshes.push_back(std::move(mesh));
    m.compute_bounds();
    return std::make_unique<render::GpuModel>(ctx, m);
}

} // namespace

float road_reflection_extent(int size, int blur) {
    // 0x341600: the blur count as a float, less 0.5, taken from the picture's far edge.
    return float(size) - (float(blur) - 0.5f);
}

std::array<u8, 3> road_reflection_color(ByteSpan env0) {
    std::array<u8, 3> c{128, 128, 128};
    if (env0.size() < 0xC20) return c;
    const float gain = rdf(env0, 0xC1C);
    for (int i = 0; i < 3; ++i) {
        const float v = std::max(rdf(env0, 0xC10 + size_t(i) * 4) * gain, 0.0f); // 0x3415F0: each channel times the gain
        c[size_t(i)] = u8(std::min(v * 128.0f + 0.5f, 255.0f));                    // 0x4AA1D8: chopped to a byte
    }
    return c;
}

RoadReflection::RoadReflection() = default;
RoadReflection::~RoadReflection() { release_blur_targets(); }

void RoadReflection::release_blur_targets() {
    if (ctx_ && ctx_->device()) {
        SDL_GPUDevice* dev = ctx_->device();
        for (SDL_GPUTexture*& t : blur_tex_) {
            if (t) SDL_ReleaseGPUTexture(dev, t);
            t = nullptr;
        }
        if (dummy_cube_) SDL_ReleaseGPUTexture(dev, dummy_cube_);
        dummy_cube_ = nullptr;
    } else {
        blur_tex_[0] = blur_tex_[1] = nullptr;
        dummy_cube_ = nullptr;
    }
    blur_tex_w_ = blur_tex_h_ = 0;
}

bool RoadReflection::ensure_blur_targets() {
    if (!ctx_ || !ctx_->device() || width_ <= 0 || height_ <= 0) return false;
    SDL_GPUDevice* dev = ctx_->device();
    if (!blur_tex_[0] || !blur_tex_[1] || blur_tex_w_ != width_ || blur_tex_h_ != height_) {
        for (SDL_GPUTexture*& t : blur_tex_) {
            if (t) SDL_ReleaseGPUTexture(dev, t);
            t = nullptr;
        }
        SDL_GPUTextureCreateInfo ti{};
        ti.type = SDL_GPU_TEXTURETYPE_2D;
        ti.format = render::GpuContext::kColorFormat;
        ti.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ti.width = u32(width_);
        ti.height = u32(height_);
        ti.layer_count_or_depth = 1;
        ti.num_levels = 1;
        ti.sample_count = SDL_GPU_SAMPLECOUNT_1;
        blur_tex_[0] = SDL_CreateGPUTexture(dev, &ti);
        blur_tex_[1] = SDL_CreateGPUTexture(dev, &ti);
        if (!blur_tex_[0] || !blur_tex_[1]) {
            LOG_WARN("Road reflection blur targets %dx%d: %s", width_, height_, SDL_GetError());
            release_blur_targets();
            return false;
        }
        blur_tex_w_ = width_;
        blur_tex_h_ = height_;
    }
    if (!dummy_cube_) {
        SDL_GPUTextureCreateInfo ci{};
        ci.type = SDL_GPU_TEXTURETYPE_CUBE;
        ci.format = render::GpuContext::kColorFormat;
        ci.usage = SDL_GPU_TEXTUREUSAGE_COLOR_TARGET | SDL_GPU_TEXTUREUSAGE_SAMPLER;
        ci.width = ci.height = 1;
        ci.layer_count_or_depth = 6;
        ci.num_levels = 1;
        ci.sample_count = SDL_GPU_SAMPLECOUNT_1;
        dummy_cube_ = SDL_CreateGPUTexture(dev, &ci);
        if (!dummy_cube_) return false;
        if (SDL_GPUCommandBuffer* cmd = SDL_AcquireGPUCommandBuffer(dev)) {
            for (u32 f = 0; f < 6; ++f) {
                SDL_GPUColorTargetInfo ct{};
                ct.texture = dummy_cube_;
                ct.layer_or_depth_plane = f;
                ct.clear_color = {0.5f, 0.5f, 0.5f, 1.0f};
                ct.load_op = SDL_GPU_LOADOP_CLEAR;
                ct.store_op = SDL_GPU_STOREOP_STORE;
                if (SDL_GPURenderPass* p = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr)) SDL_EndGPURenderPass(p);
            }
            SDL_SubmitGPUCommandBuffer(cmd);
        }
    }
    return true;
}

bool RoadReflection::load(render::GpuContext& ctx, const gt3r::Vfs& vfs, ByteSpan course, ByteSpan env0, bool gt4) {
    release_blur_targets();
    ctx_ = &ctx;
    gt4_ = gt4;
    blur_ = 0;
    blur_quad_.reset();
    for (Composite& c : composites_) c = Composite{};
    if (!gt4) return wet_.load(ctx, vfs, course, env0);
    if (env0.size() < 0xE80) return false;
    blur_ = int(std::clamp<u32>(rd32(env0, 0xC2C), 0, 16));
    color_ = road_reflection_color(env0);
    // The shared engine's pass draws the picture without blur passes: ours follow.
    Bytes env(env0.begin(), env0.end());
    std::memset(env.data() + 0xC2C, 0, 4);
    if (!wet_.load(ctx, vfs, course, env)) return false;
    width_ = wet_.params().width, height_ = wet_.params().height;
    // A blur pass: the whole other buffer through an NDC quad, texture coordinates (0.5, 0.5) .. (w + 0.5, h + 0.5) texels
    // (0x3414C8 .. 0x341534): each pixel the GS's filter of its own texel and the next ones right and down.
    const float du = 0.5f / float(width_), dv = 0.5f / float(height_);
    blur_quad_ = make_quad(ctx, {render::Vec3{-1, 1, 0}, {1, 1, 0}, {1, -1, 0}, {-1, -1, 0}},
                           {{{du, dv}, {1 + du, dv}, {1 + du, 1 + dv}, {du, 1 + dv}}}, 0xFFFFFFFFu, kQuadFlags);
    LOG_INFO("Road reflection: GT4's %d blur pass(es) and composite (0 .. %.1f x %.1f texels, color %d %d %d)", blur_,
             double(road_reflection_extent(width_, blur_)), double(road_reflection_extent(height_, blur_)), color_[0], color_[1], color_[2]);
    return true;
}

SDL_GPUTexture* RoadReflection::render(render::View3D& v, const render::Mat4& view, const render::Mat4& proj, const render::Vec3& eye,
                                       const std::vector<render::DrawItem>& items, const render::DrawOptions& main) {
    SDL_GPUTexture* t = wet_.render(v, view, proj, eye, items, main);
    if (!t || !blur_quad_ || blur_ <= 0) return t;
    // Run all 2D GS-bilinear blur passes in 1x MSAA without a depth buffer inside a single
    // command buffer (no MSAA resolve, no depth clear/store, one submit per eye).
    if (ctx_ && blur_quad_->valid() && ensure_blur_targets()) {
        render::PipelineKey key;
        key.blend = render::BlendMode::Opaque;
        key.cull = render::CullMode::None;
        key.depth_write = false;
        key.single = true;
        key.plain = true;
        key.gs_filter = true;
        SDL_GPUGraphicsPipeline* pipe = ctx_->pipeline(key);
        SDL_GPUCommandBuffer* cmd = pipe ? SDL_AcquireGPUCommandBuffer(ctx_->device()) : nullptr;
        if (pipe && cmd) {
            BlurVertexUniforms vu{};
            const render::Mat4 id = render::Mat4::identity();
            std::memcpy(vu.mvp, id.m.data(), sizeof(vu.mvp));
            std::memcpy(vu.model, id.m.data(), sizeof(vu.model));
            std::memcpy(vu.normal_mat, id.m.data(), sizeof(vu.normal_mat));
            const BlurVertexLighting vl{};
            BlurFragmentUniforms fu{};
            fu.params[0] = -1.0f; // alpha test off
            fu.params[1] = 1.0f;  // unlit
            for (float& c : fu.tint) c = 1.0f;
            fu.output[2] = 1.0f; // gs_bilinear (4-tap GS filter)
            fu.wheel_steps[0] = float(width_);
            fu.wheel_steps[1] = float(height_);

            SDL_GPUTexture* cube = v.env_cube() ? v.env_cube() : dummy_cube_;
            SDL_GPUSampler* samp = ctx_->sampler(true, true);
            const SDL_GPUBufferBinding vb{blur_quad_->vertex_buffer(), 0};
            const SDL_GPUBufferBinding ib{blur_quad_->index_buffer(), 0};
            const SDL_GPUViewport vp{0, 0, float(width_), float(height_), 0, 1};
            const SDL_Rect sc{0, 0, width_, height_};
            SDL_GPUTexture* cur = t;
            bool ok = true;
            for (int k = 0; k < blur_; ++k) {
                SDL_GPUTexture* dst = blur_tex_[k & 1];
                SDL_GPUColorTargetInfo ct{};
                ct.texture = dst;
                ct.load_op = SDL_GPU_LOADOP_DONT_CARE;
                ct.store_op = SDL_GPU_STOREOP_STORE;
                ct.cycle = (k < 2);
                SDL_GPURenderPass* pass = SDL_BeginGPURenderPass(cmd, &ct, 1, nullptr);
                if (!pass) {
                    ok = false;
                    break;
                }
                SDL_SetGPUViewport(pass, &vp);
                SDL_SetGPUScissor(pass, &sc);
                SDL_BindGPUGraphicsPipeline(pass, pipe);
                SDL_BindGPUVertexBuffers(pass, 0, &vb, 1);
                SDL_BindGPUIndexBuffer(pass, &ib, SDL_GPU_INDEXELEMENTSIZE_32BIT);
                SDL_PushGPUVertexUniformData(cmd, 0, &vu, sizeof(vu));
                SDL_PushGPUVertexUniformData(cmd, 1, &vl, sizeof(vl));
                SDL_PushGPUFragmentUniformData(cmd, 0, &fu, sizeof(fu));
                const SDL_GPUTextureSamplerBinding sbs[3] = {
                    {cur, samp},
                    {cube, samp},
                    {ctx_->white_texture(), samp},
                };
                SDL_BindGPUFragmentSamplers(pass, 0, sbs, 3);
                SDL_DrawGPUIndexedPrimitives(pass, 6, 1, 0, 0, 0);
                SDL_EndGPURenderPass(pass);
                cur = dst;
            }
            if (ok && SDL_SubmitGPUCommandBuffer(cmd)) return cur;
            if (!ok) SDL_CancelGPUCommandBuffer(cmd);
        }
    }
    render::DrawOptions bo;
    for (float& c : bo.clear) c = 0;
    bo.fog = false;
    bo.frustum_cull = false;
    bo.sort_blended = false;
    for (int k = 0; k < blur_; ++k) { // (the engine's picture is its slot 0; the passes take 1 and 2 by turns)
        render::DrawItem it{blur_quad_.get(), {}, 0};
        it.texture = t;
        it.gs_bilinear = true;
        it.wheel_steps = {float(width_), float(height_), 0, 0};
        t = v.render_offscreen(1 + (k & 1), width_, height_, {}, {}, {0, 0, 0}, {it}, bo);
        if (!t) return nullptr;
    }
    return t;
}

const render::GpuModel* RoadReflection::composite(const render::Frustum& fr) {
    auto same = [&](const render::Frustum& a) {
        return std::fabs(a.left - fr.left) < 1e-5f && std::fabs(a.right - fr.right) < 1e-5f && std::fabs(a.down - fr.down) < 1e-5f &&
               std::fabs(a.up - fr.up) < 1e-5f;
    };
    Composite* c = nullptr;
    for (Composite& k : composites_)
        if (k.quad && same(k.fr)) c = &k;
    if (!c) {
        c = composites_[0].used <= composites_[1].used ? &composites_[0] : &composites_[1];
        c->fr = fr;
        // The engine's quad: camera space just past the near plane, 1 % beyond the frustum on each side. Its texture
        // coordinates put (0, 0) and (w + 0.5 - n, h + 0.5 - n) texels at the frustum's edges.
        const float d = 0.105f * 1.01f;
        const float l = fr.left * d, r = fr.right * d, b = fr.down * d, t = fr.up * d;
        const std::array<render::Vec3, 4> pos = {render::Vec3{l, t, -0.105f}, {r, t, -0.105f}, {r, b, -0.105f}, {l, b, -0.105f}};
        const float us = road_reflection_extent(width_, blur_) / float(width_), vs = road_reflection_extent(height_, blur_) / float(height_);
        const float w = fr.right - fr.left, h = fr.up - fr.down;
        const float u0 = (fr.left * 1.01f - fr.left) / w * us, u1 = (fr.right * 1.01f - fr.left) / w * us;
        const float v0 = (fr.up - fr.up * 1.01f) / h * vs, v1 = (fr.up - fr.down * 1.01f) / h * vs;
        // (A GS byte g is g / 128; the quad's bytes are over 255, rounded up so that the shader's truncation of
        // texel x color gives the GS's (texel x g) >> 7.)
        auto byte = [](u8 g) { return u32(std::min(255, (int(g) * 255 + 127) / 128)); };
        const u32 color = byte(color_[0]) | byte(color_[1]) << 8 | byte(color_[2]) << 16 | 0xFF000000u;
        c->quad = make_quad(*ctx_, pos, {{{u0, v0}, {u1, v0}, {u1, v1}, {u0, v1}}}, color, scene::kAlphaBlend | kQuadFlags);
    }
    c->used = ++uses_;
    return c->quad.get();
}

void RoadReflection::add_frame_items(std::vector<render::DrawItem>& items, const render::Mat4& view, const render::Frustum& fr,
                                     SDL_GPUTexture* buffer, float near) {
    const size_t first = items.size();
    wet_.add_frame_items(items, view, fr, buffer);
    if (items.size() == first || !ctx_) return;
    // The clear's and the composite's quads past the view's near plane: scaled about the camera, so each still covers the
    // frustum as it did (the mask is the road's own, in course space).
    if (const float k = near / 0.1f; k > 1) {
        const render::Mat4 cam = render::inverse(view); // (the quads' place; the mask's is the course's)
        for (size_t i = first; i < items.size(); ++i)
            if (items[i].transform.m == cam.m) items[i].transform = cam * render::scale({k, k, k});
    }
    if (!gt4_) return;
    // The engine's last item is its composite: the same item through GT4's quad.
    render::DrawItem& comp = items.back();
    if (comp.texture != buffer) return;
    if (const render::GpuModel* q = composite(fr)) comp.model = q;
}

} // namespace gt4r::race
