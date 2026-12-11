#include "renderer.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <thread>

CameraBasis compute_camera_basis(const CameraState& cam) {
    CameraBasis b{};
    const float cy = std::cos(cam.yaw);
    const float sy = std::sin(cam.yaw);
    const float cp = std::cos(cam.pitch);
    const float sp = std::sin(cam.pitch);

    if (cam.z_up) {
        // Z-up CAD turntable: singularity-free even at pitch = +-90 deg
        b.eye_dir[0] = cp * cy;
        b.eye_dir[1] = cp * sy;
        b.eye_dir[2] = sp;

        b.right[0] = -sy;
        b.right[1] =  cy;
        b.right[2] =  0.0f;

        // up = eye_dir x right
        b.up[0] = b.eye_dir[1] * b.right[2] - b.eye_dir[2] * b.right[1];
        b.up[1] = b.eye_dir[2] * b.right[0] - b.eye_dir[0] * b.right[2];
        b.up[2] = b.eye_dir[0] * b.right[1] - b.eye_dir[1] * b.right[0];
    } else {
        // Y-up turntable (X right, Y up, Z front)
        b.eye_dir[0] = -cp * sy;
        b.eye_dir[1] =  sp;
        b.eye_dir[2] =  cp * cy;

        b.right[0] = cy;
        b.right[1] = 0.0f;
        b.right[2] = sy;

        b.up[0] = b.eye_dir[1] * b.right[2] - b.eye_dir[2] * b.right[1];
        b.up[1] = b.eye_dir[2] * b.right[0] - b.eye_dir[0] * b.right[2];
        b.up[2] = b.eye_dir[0] * b.right[1] - b.eye_dir[1] * b.right[0];
    }
    return b;
}

namespace {

struct ProjVert {
    float vx, vy, vz; // view space (camera at origin, looking down -vz; so visible has vz < -z_near)
    float sx, sy;     // screen pixel coordinates
    float ndc_z;      // normalized depth [0..1], smaller = closer
    float inv_w;      // 1 / (-vz) for perspective, 1.0 for ortho
    float shade;      // diffuse+ambient multiplier [0..1.35]
    float spec;       // specular additive [0..1]
};

inline uint32_t pack_argb(uint8_t r, uint8_t g, uint8_t b) {
    return 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
}

inline uint8_t clamp_u8(int v) {
    return static_cast<uint8_t>(v < 0 ? 0 : (v > 255 ? 255 : v));
}

inline uint32_t shade_color(uint32_t base_col, float shade, float spec) {
    int br = static_cast<int>((base_col >> 16) & 0xFFu);
    int bg = static_cast<int>((base_col >> 8) & 0xFFu);
    int bb = static_cast<int>(base_col & 0xFFu);
    int sp = static_cast<int>(spec * 215.0f);
    int r = static_cast<int>(br * shade) + sp;
    int g = static_cast<int>(bg * shade) + sp;
    int b = static_cast<int>(bb * shade) + sp;
    return pack_argb(clamp_u8(r), clamp_u8(g), clamp_u8(b));
}

inline uint32_t blend_xray(uint32_t dst, uint32_t src, int alpha256) {
    int sr = (src >> 16) & 0xFF;
    int sg = (src >> 8) & 0xFF;
    int sb = src & 0xFF;
    int dr = (dst >> 16) & 0xFF;
    int dg = (dst >> 8) & 0xFF;
    int db = dst & 0xFF;
    int inv = 256 - alpha256;
    return pack_argb(
        static_cast<uint8_t>((sr * alpha256 + dr * inv) >> 8),
        static_cast<uint8_t>((sg * alpha256 + dg * inv) >> 8),
        static_cast<uint8_t>((sb * alpha256 + db * inv) >> 8)
    );
}

void fill_gradient_background(uint32_t* buf, float* zbuf, int w, int h, bool dark) {
    const int top_r = dark ? 30 : 244;
    const int top_g = dark ? 35 : 247;
    const int top_b = dark ? 46 : 251;
    const int bot_r = dark ? 17 : 216;
    const int bot_g = dark ? 20 : 223;
    const int bot_b = dark ? 27 : 233;

    const int denom = std::max(1, h - 1);
    for (int y = 0; y < h; ++y) {
        int r = top_r + (bot_r - top_r) * y / denom;
        int g = top_g + (bot_g - top_g) * y / denom;
        int b = top_b + (bot_b - top_b) * y / denom;
        uint32_t col = pack_argb(static_cast<uint8_t>(r), static_cast<uint8_t>(g), static_cast<uint8_t>(b));
        uint32_t* row = buf + static_cast<size_t>(y) * w;
        float* zrow = zbuf + static_cast<size_t>(y) * w;
        std::fill(row, row + w, col);
        std::fill(zrow, zrow + w, 1.0e30f);
    }
}

void draw_line_depth(uint32_t* fb, float* zb, int w, int h,
                     float x0, float y0, float z0,
                     float x1, float y1, float z1,
                     uint32_t color, int alpha256, bool ignore_depth, int thickness) {
    float dx = x1 - x0;
    float dy = y1 - y0;
    float adx = std::fabs(dx);
    float ady = std::fabs(dy);
    float steps_f = std::max(adx, ady);
    if (steps_f < 0.5f) return;

    // Trivial screen reject
    if ((x0 < -2 && x1 < -2) || (x0 > w + 1 && x1 > w + 1) ||
        (y0 < -2 && y1 < -2) || (y0 > h + 1 && y1 > h + 1)) {
        return;
    }

    // Clip parametric t to [0..w-1] x [0..h-1] so zoomed-in huge lines stay fast
    float t0 = 0.0f, t1 = 1.0f;
    auto clip_axis = [&](float p, float q) -> bool {
        if (std::fabs(p) < 1e-8f) return q >= 0.0f;
        float r = q / p;
        if (p < 0.0f) {
            if (r > t1) return false;
            if (r > t0) t0 = r;
        } else {
            if (r < t0) return false;
            if (r < t1) t1 = r;
        }
        return true;
    };
    if (!clip_axis(-dx, x0) || !clip_axis(dx, float(w - 1) - x0) ||
        !clip_axis(-dy, y0) || !clip_axis(dy, float(h - 1) - y0)) {
        return;
    }

    float cx0 = x0 + dx * t0, cy0 = y0 + dy * t0, cz0 = z0 + (z1 - z0) * t0;
    float cx1 = x0 + dx * t1, cy1 = y0 + dy * t1, cz1 = z0 + (z1 - z0) * t1;
    int steps = std::max(1, static_cast<int>(std::ceil(std::max(std::fabs(cx1 - cx0), std::fabs(cy1 - cy0)))));
    float inv_s = 1.0f / static_cast<float>(steps);
    float sx = (cx1 - cx0) * inv_s;
    float sy = (cy1 - cy0) * inv_s;
    float sz = (cz1 - cz0) * inv_s;

    bool steep = std::fabs(cy1 - cy0) > std::fabs(cx1 - cx0);
    float px = cx0, py = cy0, pz = cz0;
    for (int i = 0; i <= steps; ++i) {
        int ix = static_cast<int>(px + 0.5f);
        int iy = static_cast<int>(py + 0.5f);
        if (ix >= 0 && ix < w && iy >= 0 && iy < h) {
            size_t idx = static_cast<size_t>(iy) * w + ix;
            if (ignore_depth || pz <= zb[idx]) {
                fb[idx] = (alpha256 >= 256) ? color : blend_xray(fb[idx], color, alpha256);
                if (thickness > 1) {
                    int nx = steep ? (ix + 1) : ix;
                    int ny = steep ? iy : (iy + 1);
                    if (nx < w && ny < h) {
                        size_t idx2 = static_cast<size_t>(ny) * w + nx;
                        if (ignore_depth || pz <= zb[idx2]) {
                            fb[idx2] = (alpha256 >= 256) ? color : blend_xray(fb[idx2], color, alpha256);
                        }
                    }
                }
            }
        }
        px += sx; py += sy; pz += sz;
    }
}

struct ScreenTri {
    float x0, y0, z0, s0, p0;
    float x1, y1, z1, s1, p1;
    float x2, y2, z2, s2, p2;
    uint32_t base_color;
    int min_y, max_y;
};

void rasterize_band(const std::vector<ScreenTri>& tris,
                    uint32_t* fb, float* zb,
                    int w, int y_start, int y_end,
                    bool xray) {
    for (const ScreenTri& t : tris) {
        if (t.max_y < y_start || t.min_y >= y_end) continue;

        int min_x = std::max(0, static_cast<int>(std::floor(std::min({t.x0, t.x1, t.x2}))));
        int max_x = std::min(w - 1, static_cast<int>(std::ceil(std::max({t.x0, t.x1, t.x2}))));
        int min_y = std::max(y_start, t.min_y);
        int max_y = std::min(y_end - 1, t.max_y);
        if (min_x > max_x || min_y > max_y) continue;

        float area = (t.x1 - t.x0) * (t.y2 - t.y0) - (t.y1 - t.y0) * (t.x2 - t.x0);
        if (std::fabs(area) < 1e-6f) continue;

        // Ensure positive winding for consistent edge equations (two-sided CAD rendering)
        float x0 = t.x0, y0 = t.y0, z0 = t.z0, s0 = t.s0, p0 = t.p0;
        float x1 = t.x1, y1 = t.y1, z1 = t.z1, s1 = t.s1, p1 = t.p1;
        float x2 = t.x2, y2 = t.y2, z2 = t.z2, s2 = t.s2, p2 = t.p2;
        if (area < 0.0f) {
            std::swap(x1, x2); std::swap(y1, y2); std::swap(z1, z2);
            std::swap(s1, s2); std::swap(p1, p2);
            area = -area;
        }
        const float inv_area = 1.0f / area;

        const float dx12 = x1 - x2, dy12 = y1 - y2;
        const float dx20 = x2 - x0, dy20 = y2 - y0;
        const float dx01 = x0 - x1, dy01 = y0 - y1;

        for (int y = min_y; y <= max_y; ++y) {
            const float py = static_cast<float>(y) + 0.5f;
            const float px_start = static_cast<float>(min_x) + 0.5f;

            // Edge functions w0(v1->v2), w1(v2->v0), w2(v0->v1)
            float w0 = (x2 - x1) * (py - y1) - (y2 - y1) * (px_start - x1);
            float w1 = (x0 - x2) * (py - y2) - (y0 - y2) * (px_start - x2);
            float w2 = (x1 - x0) * (py - y0) - (y1 - y0) * (px_start - x0);

            const float step_w0 = -(y2 - y1);
            const float step_w1 = -(y0 - y2);
            const float step_w2 = -(y1 - y0);
            (void)dx12; (void)dy12; (void)dx20; (void)dy20; (void)dx01; (void)dy01;

            uint32_t* frow = fb + static_cast<size_t>(y) * w;
            float*    zrow = zb + static_cast<size_t>(y) * w;

            for (int x = min_x; x <= max_x; ++x) {
                if (w0 >= 0.0f && w1 >= 0.0f && w2 >= 0.0f) {
                    float b0 = w0 * inv_area;
                    float b1 = w1 * inv_area;
                    float b2 = 1.0f - b0 - b1;
                    float z = b0 * z0 + b1 * z1 + b2 * z2;
                    if (xray) {
                        float sh = b0 * s0 + b1 * s1 + b2 * s2;
                        float sp = b0 * p0 + b1 * p1 + b2 * p2;
                        uint32_t col = shade_color(t.base_color, sh, sp);
                        frow[x] = blend_xray(frow[x], col, 96);
                        if (z < zrow[x]) zrow[x] = z;
                    } else if (z < zrow[x]) {
                        zrow[x] = z;
                        float sh = b0 * s0 + b1 * s1 + b2 * s2;
                        float sp = b0 * p0 + b1 * p1 + b2 * p2;
                        frow[x] = shade_color(t.base_color, sh, sp);
                    }
                }
                w0 += step_w0;
                w1 += step_w1;
                w2 += step_w2;
            }
        }
    }
}

} // namespace

void SoftwareRenderer::render(const MeshData& mesh,
                              const CameraState& cam,
                              int out_width,
                              int out_height,
                              uint8_t* out_argb32,
                              int out_stride,
                              int ssaa) {
    if (out_width <= 0 || out_height <= 0 || !out_argb32) return;
    ssaa = (ssaa >= 2) ? 2 : 1;

    const int rw = out_width * ssaa;
    const int rh = out_height * ssaa;
    const size_t npix = static_cast<size_t>(rw) * rh;
    if (fb_color_.size() < npix) fb_color_.resize(npix);
    if (fb_depth_.size() < npix) fb_depth_.resize(npix);

    fill_gradient_background(fb_color_.data(), fb_depth_.data(), rw, rh, cam.dark_theme);

    if (mesh.empty()) {
        // Blit empty gradient
        for (int y = 0; y < out_height; ++y) {
            uint32_t* dst = reinterpret_cast<uint32_t*>(out_argb32 + static_cast<size_t>(y) * out_stride);
            const uint32_t* src = fb_color_.data() + static_cast<size_t>(y * ssaa) * rw;
            if (ssaa == 1) {
                std::memcpy(dst, src, static_cast<size_t>(out_width) * 4);
            } else {
                for (int x = 0; x < out_width; ++x) dst[x] = src[x * 2];
            }
        }
        return;
    }

    const CameraBasis basis = compute_camera_basis(cam);
    const float cx = 0.5f * (mesh.bbox_min[0] + mesh.bbox_max[0]);
    const float cy = 0.5f * (mesh.bbox_min[1] + mesh.bbox_max[1]);
    const float cz = 0.5f * (mesh.bbox_min[2] + mesh.bbox_max[2]);
    const float dx = mesh.bbox_max[0] - mesh.bbox_min[0];
    const float dy = mesh.bbox_max[1] - mesh.bbox_min[1];
    const float dz = mesh.bbox_max[2] - mesh.bbox_min[2];
    const float radius = std::max(1e-4f, 0.5f * std::sqrt(dx * dx + dy * dy + dz * dz));

    const float fov_y = 36.0f * (3.1415926535f / 180.0f);
    const float tan_half_fov = std::tan(0.5f * fov_y);
    const float aspect = static_cast<float>(rw) / static_cast<float>(rh);
    // Fit sphere cleanly inside min(width, height)
    const float fit_factor = (aspect < 1.0f) ? (1.0f / aspect) : 1.0f;
    const float base_dist = (radius * 1.18f * fit_factor) / tan_half_fov;
    const float cam_dist = std::max(radius * 0.02f, base_dist / std::max(0.02f, cam.zoom));

    // Camera target shifted by screen-aligned pan
    const float tx = cx - basis.right[0] * cam.pan_x - basis.up[0] * cam.pan_y;
    const float ty = cy - basis.right[1] * cam.pan_x - basis.up[1] * cam.pan_y;
    const float tz = cz - basis.right[2] * cam.pan_x - basis.up[2] * cam.pan_y;

    const float eye_x = tx + basis.eye_dir[0] * cam_dist;
    const float eye_y = ty + basis.eye_dir[1] * cam_dist;
    const float eye_z = tz + basis.eye_dir[2] * cam_dist;

    // Tight near & far clip planes around bounding sphere in view space
    // Center in view space is at depth = cam_dist (plus pan offset along eye_dir = 0)
    const float z_near = cam.ortho ? -radius * 8.0f : std::max(radius * 0.005f, cam_dist - radius * 2.2f);
    const float z_far  = cam.ortho ?  radius * 8.0f : (cam_dist + radius * 2.5f);
    const float z_span = std::max(1e-5f, z_far - z_near);

    const float ortho_half_h = (radius * 1.18f * fit_factor) / std::max(0.02f, cam.zoom);
    const float ortho_half_w = ortho_half_h * aspect;
    const float proj_y = 1.0f / tan_half_fov;
    const float proj_x = proj_y / aspect;
    const float half_w = 0.5f * static_cast<float>(rw);
    const float half_h = 0.5f * static_cast<float>(rh);

    // Studio lighting directions in view space (camera at origin looking down -Z, so +Z is toward viewer)
    // Key light: top-left-front; Fill light: bottom-right-front; Rim light: top-back
    const float key_l[3]  = { -0.42f,  0.58f,  0.69685f };
    const float fill_l[3] = {  0.62f, -0.35f,  0.70178f };
    // Halfway vector for key light + view(0,0,1)
    const float half_v[3] = { -0.2449f, 0.3382f, 0.9085f };

    const uint32_t n_verts = mesh.vert_count();
    std::vector<ProjVert> pverts(n_verts);

    const float* pos = mesh.positions.data();
    const float* nrm = mesh.normals.data();

    for (uint32_t i = 0; i < n_verts; ++i) {
        float px = pos[i * 3]     - eye_x;
        float py = pos[i * 3 + 1] - eye_y;
        float pz = pos[i * 3 + 2] - eye_z;

        // View space: vx right, vy up, depth_pos = distance in front of eye = -(p . eye_dir)
        float vx = px * basis.right[0] + py * basis.right[1] + pz * basis.right[2];
        float vy = px * basis.up[0]    + py * basis.up[1]    + pz * basis.up[2];
        float depth = -(px * basis.eye_dir[0] + py * basis.eye_dir[1] + pz * basis.eye_dir[2]);

        ProjVert& pv = pverts[i];
        pv.vx = vx;
        pv.vy = vy;
        pv.vz = depth; // > 0 in front of camera

        if (cam.ortho) {
            pv.sx = half_w + (vx / ortho_half_w) * half_w;
            pv.sy = half_h - (vy / ortho_half_h) * half_h;
            pv.ndc_z = (depth - z_near) / z_span;
            pv.inv_w = 1.0f;
        } else {
            float safe_d = std::max(z_near * 0.25f, depth);
            float inv_d = 1.0f / safe_d;
            pv.sx = half_w + (vx * proj_x * inv_d) * half_w;
            pv.sy = half_h - (vy * proj_y * inv_d) * half_h;
            // Linear view-space depth in [0..1] gives rock-solid precision with zero perspective z-fighting!
            pv.ndc_z = (depth - z_near) / z_span;
            pv.inv_w = inv_d;
        }

        // Transform normal to view space
        float nx_w = nrm[i * 3], ny_w = nrm[i * 3 + 1], nz_w = nrm[i * 3 + 2];
        float vnx = nx_w * basis.right[0]   + ny_w * basis.right[1]   + nz_w * basis.right[2];
        float vny = nx_w * basis.up[0]      + ny_w * basis.up[1]      + nz_w * basis.up[2];
        float vnz = nx_w * basis.eye_dir[0] + ny_w * basis.eye_dir[1] + nz_w * basis.eye_dir[2];

        // Two-sided CAD lighting: flip normal toward viewer if back-facing
        if (vnz < 0.0f) { vnx = -vnx; vny = -vny; vnz = -vnz; }

        float diff_key  = std::max(0.0f, vnx * key_l[0]  + vny * key_l[1]  + vnz * key_l[2]);
        float diff_fill = std::max(0.0f, vnx * fill_l[0] + vny * fill_l[1] + vnz * fill_l[2]);
        float hemi      = 0.5f + 0.5f * vny;
        float fresnel   = 1.0f - std::min(1.0f, vnz);

        pv.shade = 0.22f + 0.12f * hemi + 0.62f * diff_key + 0.20f * diff_fill + 0.08f * fresnel * fresnel;

        float ndoth = std::max(0.0f, vnx * half_v[0] + vny * half_v[1] + vnz * half_v[2]);
        float s2 = ndoth * ndoth;
        float s8 = s2 * s2 * s2 * s2;
        float s32 = s8 * s8 * s8 * s8;
        pv.spec = 0.26f * s32;
    }

    // Build screen-space triangles (with near-plane clip for perspective)
    const uint32_t n_tris = mesh.tri_count();
    if (cam.mode != RenderMode::WIREFRAME && n_tris > 0) {
        std::vector<ScreenTri> stris;
        stris.reserve(n_tris);

        auto project_clipped = [&](const ProjVert& v, float& sx, float& sy, float& nz) {
            if (cam.ortho) {
                sx = half_w + (v.vx / ortho_half_w) * half_w;
                sy = half_h - (v.vy / ortho_half_h) * half_h;
                nz = (v.vz - z_near) / z_span;
            } else {
                float inv_d = 1.0f / v.vz;
                sx = half_w + (v.vx * proj_x * inv_d) * half_w;
                sy = half_h - (v.vy * proj_y * inv_d) * half_h;
                nz = (v.vz - z_near) / z_span;
            }
        };

        auto emit_tri = [&](const ProjVert& a, const ProjVert& b, const ProjVert& c, uint32_t col, bool already_projected) {
            ScreenTri st{};
            if (already_projected) {
                st.x0 = a.sx; st.y0 = a.sy; st.z0 = a.ndc_z;
                st.x1 = b.sx; st.y1 = b.sy; st.z1 = b.ndc_z;
                st.x2 = c.sx; st.y2 = c.sy; st.z2 = c.ndc_z;
            } else {
                project_clipped(a, st.x0, st.y0, st.z0);
                project_clipped(b, st.x1, st.y1, st.z1);
                project_clipped(c, st.x2, st.y2, st.z2);
            }
            // Frustum screen bounds reject
            float min_xf = std::min({st.x0, st.x1, st.x2});
            float max_xf = std::max({st.x0, st.x1, st.x2});
            float min_yf = std::min({st.y0, st.y1, st.y2});
            float max_yf = std::max({st.y0, st.y1, st.y2});
            if (max_xf < 0.0f || min_xf >= float(rw) || max_yf < 0.0f || min_yf >= float(rh)) return;

            st.s0 = a.shade; st.p0 = a.spec;
            st.s1 = b.shade; st.p1 = b.spec;
            st.s2 = c.shade; st.p2 = c.spec;
            st.base_color = col;
            st.min_y = std::max(0, static_cast<int>(std::floor(min_yf)));
            st.max_y = std::min(rh - 1, static_cast<int>(std::ceil(max_yf)));
            if (st.min_y <= st.max_y) stris.push_back(st);
        };

        const uint32_t* idx = mesh.indices.data();
        const uint32_t* tcols = mesh.tri_colors.data();
        for (uint32_t t = 0; t < n_tris; ++t) {
            const ProjVert& v0 = pverts[idx[t * 3]];
            const ProjVert& v1 = pverts[idx[t * 3 + 1]];
            const ProjVert& v2 = pverts[idx[t * 3 + 2]];
            const uint32_t col = tcols[t];

            if (cam.ortho || (v0.vz >= z_near && v1.vz >= z_near && v2.vz >= z_near)) {
                emit_tri(v0, v1, v2, col, true);
            } else if (v0.vz < z_near && v1.vz < z_near && v2.vz < z_near) {
                continue;
            } else {
                // Sutherland-Hodgman clip against vz >= z_near
                ProjVert poly[4];
                int n_out = 0;
                const ProjVert* in_v[3] = { &v0, &v1, &v2 };
                for (int e = 0; e < 3; ++e) {
                    const ProjVert& cur = *in_v[e];
                    const ProjVert& nxt = *in_v[(e + 1) % 3];
                    bool cur_in = cur.vz >= z_near;
                    bool nxt_in = nxt.vz >= z_near;
                    if (cur_in) poly[n_out++] = cur;
                    if (cur_in != nxt_in) {
                        float alpha = (z_near - cur.vz) / (nxt.vz - cur.vz);
                        ProjVert ip{};
                        ip.vx = cur.vx + (nxt.vx - cur.vx) * alpha;
                        ip.vy = cur.vy + (nxt.vy - cur.vy) * alpha;
                        ip.vz = z_near;
                        ip.shade = cur.shade + (nxt.shade - cur.shade) * alpha;
                        ip.spec  = cur.spec  + (nxt.spec  - cur.spec)  * alpha;
                        poly[n_out++] = ip;
                    }
                }
                if (n_out >= 3) emit_tri(poly[0], poly[1], poly[2], col, false);
                if (n_out == 4) emit_tri(poly[0], poly[2], poly[3], col, false);
            }
        }

        // Parallelize across horizontal bands when worthwhile
        const bool is_xray = (cam.mode == RenderMode::XRAY);
        unsigned int hw = std::thread::hardware_concurrency();
        int n_threads = (stris.size() > 1500 && rh >= 128) ? static_cast<int>(std::clamp(hw, 2u, 8u)) : 1;
        if (n_threads <= 1) {
            rasterize_band(stris, fb_color_.data(), fb_depth_.data(), rw, 0, rh, is_xray);
        } else {
            std::vector<std::thread> workers;
            workers.reserve(n_threads - 1);
            int band_h = (rh + n_threads - 1) / n_threads;
            for (int ti = 1; ti < n_threads; ++ti) {
                int y0 = ti * band_h;
                int y1 = std::min(rh, y0 + band_h);
                if (y0 < y1) {
                    workers.emplace_back(rasterize_band, std::cref(stris),
                                         fb_color_.data(), fb_depth_.data(), rw, y0, y1, is_xray);
                }
            }
            rasterize_band(stris, fb_color_.data(), fb_depth_.data(), rw, 0, std::min(rh, band_h), is_xray);
            for (auto& th : workers) th.join();
        }
    }

    // Draw topological B-Rep / sharp feature edges (or full wireframe in WIREFRAME mode)
    const bool draw_feature_edges = (cam.mode == RenderMode::SHADED_EDGES ||
                                     cam.mode == RenderMode::XRAY ||
                                     cam.mode == RenderMode::WIREFRAME ||
                                     n_tris == 0);
    const float depth_bias = -0.0015f;

    auto draw_3d_segment = [&](const ProjVert& a, const ProjVert& b, uint32_t col, int alpha256, bool no_depth, int thick) {
        ProjVert p0 = a, p1 = b;
        if (!cam.ortho) {
            if (p0.vz < z_near && p1.vz < z_near) return;
            if (p0.vz < z_near || p1.vz < z_near) {
                float t = (z_near - p0.vz) / (p1.vz - p0.vz);
                ProjVert ip{};
                ip.vx = p0.vx + (p1.vx - p0.vx) * t;
                ip.vy = p0.vy + (p1.vy - p0.vy) * t;
                ip.vz = z_near;
                float inv_d = 1.0f / z_near;
                ip.sx = half_w + (ip.vx * proj_x * inv_d) * half_w;
                ip.sy = half_h - (ip.vy * proj_y * inv_d) * half_h;
                ip.ndc_z = 0.0f;
                if (p0.vz < z_near) p0 = ip;
                else p1 = ip;
            }
        }
        draw_line_depth(fb_color_.data(), fb_depth_.data(), rw, rh,
                        p0.sx, p0.sy, p0.ndc_z + depth_bias,
                        p1.sx, p1.sy, p1.ndc_z + depth_bias,
                        col, alpha256, no_depth, thick);
    };

    if (cam.mode == RenderMode::WIREFRAME && n_tris > 0) {
        uint32_t mesh_wire_col = cam.dark_theme ? pack_argb(88, 128, 175) : pack_argb(115, 140, 175);
        const uint32_t* idx = mesh.indices.data();
        // Subsample ultra-dense triangle wireframes above 150k tris so wireframe stays instant
        uint32_t step = (n_tris > 150000u) ? (n_tris / 100000u + 1u) : 1u;
        for (uint32_t t = 0; t < n_tris; t += step) {
            const ProjVert& v0 = pverts[idx[t * 3]];
            const ProjVert& v1 = pverts[idx[t * 3 + 1]];
            const ProjVert& v2 = pverts[idx[t * 3 + 2]];
            draw_3d_segment(v0, v1, mesh_wire_col, 140, true, 1);
            draw_3d_segment(v1, v2, mesh_wire_col, 140, true, 1);
            draw_3d_segment(v2, v0, mesh_wire_col, 140, true, 1);
        }
    }

    if (draw_feature_edges && mesh.edge_count() > 0) {
        uint32_t edge_col;
        int alpha = 215;
        bool ignore_z = false;
        if (cam.mode == RenderMode::WIREFRAME || n_tris == 0) {
            edge_col = cam.dark_theme ? pack_argb(215, 232, 250) : pack_argb(24, 34, 48);
            alpha = 245;
            ignore_z = true;
        } else if (cam.mode == RenderMode::XRAY) {
            edge_col = cam.dark_theme ? pack_argb(190, 225, 255) : pack_argb(30, 55, 90);
            alpha = 175;
            ignore_z = true;
        } else {
            edge_col = cam.dark_theme ? pack_argb(18, 22, 30) : pack_argb(28, 34, 44);
            alpha = 205;
            ignore_z = false;
        }
        const int thick = (ssaa >= 2) ? 2 : 1;
        const uint32_t n_edges = mesh.edge_count();
        const uint32_t* ed = mesh.edges.data();
        for (uint32_t e = 0; e < n_edges; ++e) {
            uint32_t ia = ed[e * 2];
            uint32_t ib = ed[e * 2 + 1];
            if (ia < n_verts && ib < n_verts) {
                draw_3d_segment(pverts[ia], pverts[ib], edge_col, alpha, ignore_z, thick);
            }
        }
    }

    // Resolve into output Cairo ARGB32 surface
    if (ssaa == 1) {
        for (int y = 0; y < out_height; ++y) {
            uint32_t* dst = reinterpret_cast<uint32_t*>(out_argb32 + static_cast<size_t>(y) * out_stride);
            const uint32_t* src = fb_color_.data() + static_cast<size_t>(y) * rw;
            std::memcpy(dst, src, static_cast<size_t>(out_width) * 4);
        }
    } else {
        // 2x2 box resolve
        for (int y = 0; y < out_height; ++y) {
            uint32_t* dst = reinterpret_cast<uint32_t*>(out_argb32 + static_cast<size_t>(y) * out_stride);
            const uint32_t* s0 = fb_color_.data() + static_cast<size_t>(y * 2) * rw;
            const uint32_t* s1 = s0 + rw;
            for (int x = 0; x < out_width; ++x) {
                uint32_t c00 = s0[x * 2];
                uint32_t c10 = s0[x * 2 + 1];
                uint32_t c01 = s1[x * 2];
                uint32_t c11 = s1[x * 2 + 1];
                // Fast SWAR 2x2 average of 0xFFRRGGBB pixels
                uint32_t rb = (((c00 & 0x00FF00FFu) + (c10 & 0x00FF00FFu) +
                                (c01 & 0x00FF00FFu) + (c11 & 0x00FF00FFu) + 0x00020002u) >> 2) & 0x00FF00FFu;
                uint32_t g  = (((c00 & 0x0000FF00u) + (c10 & 0x0000FF00u) +
                                (c01 & 0x0000FF00u) + (c11 & 0x0000FF00u) + 0x00000200u) >> 2) & 0x0000FF00u;
                dst[x] = 0xFF000000u | rb | g;
            }
        }
    }
}
