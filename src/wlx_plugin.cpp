#include "../include/wlxplugin.h"
#include "gtk_shim.h"
#include "mesh.h"
#include "renderer.h"

#include <algorithm>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <dlfcn.h>
#include <memory>
#include <mutex>
#include <string>
#include <sys/stat.h>
#include <thread>
#include <unordered_set>
#include <vector>

namespace {

GtkApi g_gtk;
std::mutex g_live_mtx;
std::unordered_set<void*> g_live_widgets;

std::string get_plugin_directory() {
    Dl_info info{};
    if (dladdr(reinterpret_cast<void*>(&ListLoad), &info) != 0 && info.dli_fname) {
        std::string full(info.dli_fname);
        auto slash = full.find_last_of('/');
        if (slash != std::string::npos) {
            return full.substr(0, slash);
        }
    }
    return ".";
}

std::string basename_of(const std::string& p) {
    auto slash = p.find_last_of("/\\");
    return (slash == std::string::npos) ? p : p.substr(slash + 1);
}

std::string ext_lower(const std::string& p) {
    auto dot = p.find_last_of('.');
    if (dot == std::string::npos) return "";
    std::string e = p.substr(dot + 1);
    for (char& c : e) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return e;
}

const char* format_badge_label(ModelFormat fmt, const std::string& path) {
    switch (fmt) {
        case ModelFormat::STL_BINARY:  return "STL Binary";
        case ModelFormat::STL_ASCII:   return "STL ASCII";
        case ModelFormat::STEP_OCCT:   return "STEP B-Rep";
        case ModelFormat::STEP_NATIVE: return "STEP";
        default: {
            std::string e = ext_lower(path);
            if (e == "stl") return "STL";
            return "STEP";
        }
    }
}

struct ToolbarButton {
    int id;
    std::string label;
    double x, y, w, h;
};

enum ToolbarAction : int {
    ACT_FIT   = 1,
    ACT_ISO   = 2,
    ACT_TOP   = 3,
    ACT_FRONT = 4,
    ACT_RIGHT = 5,
    ACT_PROJ  = 6,
    ACT_MODE  = 7,
    ACT_UP    = 8,
    ACT_THEME = 9,
};

struct ViewerInstance;

struct AsyncShared {
    std::mutex mtx;
    ViewerInstance* owner = nullptr;
    bool destroyed = false;
    uint64_t seq = 0;

    bool has_completed = false;
    uint64_t completed_seq = 0;
    bool ok = false;
    MeshData mesh;
    std::string error;
};

struct ViewerInstance {
    GtkWidget* widget = nullptr;
    std::string plugin_dir;
    std::string file_path;
    std::string file_name;

    MeshData mesh;
    CameraState cam;
    SoftwareRenderer renderer;

    bool loading = false;
    std::string error_msg;
    std::chrono::steady_clock::time_point load_start_time;
    double spinner_angle = 0.0;
    guint spinner_timer_id = 0;
    guint ssaa_timer_id = 0;

    // Cached rendered 3D frame surface
    cairo_surface_t* cached_surface = nullptr;
    int cached_w = 0;
    int cached_h = 0;
    int cached_ssaa = 0;
    bool scene_dirty = true;

    // Mouse interaction state
    bool dragging = false;
    int drag_mode = 0; // 1 = orbit, 2 = pan
    double last_mx = 0.0;
    double last_my = 0.0;
    int hover_btn_id = 0;
    std::vector<ToolbarButton> buttons;

    std::shared_ptr<AsyncShared> async_state;

    ViewerInstance() {
        async_state = std::make_shared<AsyncShared>();
        async_state->owner = this;
    }

    ~ViewerInstance() {
        if (spinner_timer_id != 0) {
            g_gtk.g_source_remove(spinner_timer_id);
            spinner_timer_id = 0;
        }
        if (ssaa_timer_id != 0) {
            g_gtk.g_source_remove(ssaa_timer_id);
            ssaa_timer_id = 0;
        }
        if (cached_surface) {
            g_gtk.cairo_surface_destroy(cached_surface);
            cached_surface = nullptr;
        }
        if (async_state) {
            std::lock_guard<std::mutex> lk(async_state->mtx);
            async_state->destroyed = true;
            async_state->owner = nullptr;
        }
    }
};

void invalidate_scene(ViewerInstance* v, bool interactive);

gboolean on_ssaa_refine_timeout(gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    v->ssaa_timer_id = 0;
    if (!v->dragging && !v->loading && !v->mesh.empty() && v->cached_ssaa < 2) {
        v->scene_dirty = true;
        g_gtk.gtk_widget_queue_draw(v->widget);
    }
    return 0; // G_SOURCE_REMOVE
}

void schedule_ssaa_refine(ViewerInstance* v) {
    if (v->ssaa_timer_id != 0) {
        g_gtk.g_source_remove(v->ssaa_timer_id);
        v->ssaa_timer_id = 0;
    }
    v->ssaa_timer_id = g_gtk.g_timeout_add(90, on_ssaa_refine_timeout, v);
}

void invalidate_scene(ViewerInstance* v, bool interactive) {
    v->scene_dirty = true;
    if (interactive) {
        v->cached_ssaa = 1;
        schedule_ssaa_refine(v);
    } else {
        v->cached_ssaa = 0;
    }
    if (v->widget) {
        g_gtk.gtk_widget_queue_draw(v->widget);
    }
}

gboolean on_spinner_tick(gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    if (!v->loading) {
        v->spinner_timer_id = 0;
        return 0;
    }
    v->spinner_angle += 0.28;
    if (v->widget) g_gtk.gtk_widget_queue_draw(v->widget);
    return 1; // keep ticking
}

gboolean on_async_deliver_main(gpointer user_data) {
    auto* sp_ptr = static_cast<std::shared_ptr<AsyncShared>*>(user_data);
    std::shared_ptr<AsyncShared> st = *sp_ptr;
    delete sp_ptr;

    ViewerInstance* v = nullptr;
    MeshData loaded_mesh;
    std::string loaded_err;
    bool ok = false;
    {
        std::lock_guard<std::mutex> lk(st->mtx);
        if (st->destroyed || !st->owner || !st->has_completed || st->completed_seq != st->seq) {
            return 0;
        }
        v = st->owner;
        ok = st->ok;
        loaded_mesh = std::move(st->mesh);
        loaded_err = std::move(st->error);
        st->has_completed = false;
    }

    v->loading = false;
    if (v->spinner_timer_id != 0) {
        g_gtk.g_source_remove(v->spinner_timer_id);
        v->spinner_timer_id = 0;
    }
    if (ok) {
        v->mesh = std::move(loaded_mesh);
        v->error_msg.clear();
    } else {
        v->mesh = MeshData{};
        v->error_msg = loaded_err.empty() ? "Could not load 3D model." : loaded_err;
    }
    invalidate_scene(v, false);
    return 0;
}

void start_file_load(ViewerInstance* v, const std::string& path, int show_flags) {
    v->file_path = path;
    v->file_name = basename_of(path);
    v->error_msg.clear();
    v->cam.reset_fit();
    if (show_flags & lcp_darkmode) {
        v->cam.dark_theme = true;
    }

    // Fast synchronous path for small STL files (< 2 MB) -> zero flicker instant preview!
    std::string ext = ext_lower(path);
    struct stat st{};
    if (ext == "stl" && stat(path.c_str(), &st) == 0 && st.st_size > 0 && st.st_size <= (2 * 1024 * 1024)) {
        uint64_t cur_seq;
        {
            std::lock_guard<std::mutex> lk(v->async_state->mtx);
            cur_seq = ++v->async_state->seq;
            (void)cur_seq;
        }
        v->loading = false;
        MeshData m;
        std::string err;
        if (load_cad_file(path, v->plugin_dir, m, err)) {
            v->mesh = std::move(m);
            v->error_msg.clear();
        } else {
            v->mesh = MeshData{};
            v->error_msg = err;
        }
        invalidate_scene(v, false);
        return;
    }

    // Asynchronous path for STEP/IGES/BREP and large STL files
    uint64_t my_seq = 0;
    {
        std::lock_guard<std::mutex> lk(v->async_state->mtx);
        my_seq = ++v->async_state->seq;
        v->async_state->has_completed = false;
    }

    v->mesh = MeshData{};
    v->loading = true;
    v->load_start_time = std::chrono::steady_clock::now();
    if (v->spinner_timer_id == 0) {
        v->spinner_timer_id = g_gtk.g_timeout_add(40, on_spinner_tick, v);
    }
    invalidate_scene(v, false);

    std::shared_ptr<AsyncShared> shared = v->async_state;
    std::string pdir = v->plugin_dir;
    std::thread([shared, my_seq, path, pdir]() {
        MeshData m;
        std::string err;
        bool ok = load_cad_file(path, pdir, m, err);
        {
            std::lock_guard<std::mutex> lk(shared->mtx);
            if (shared->destroyed || shared->seq != my_seq) return;
            shared->ok = ok;
            shared->mesh = std::move(m);
            shared->error = std::move(err);
            shared->completed_seq = my_seq;
            shared->has_completed = true;
        }
        auto* payload = new std::shared_ptr<AsyncShared>(shared);
        g_gtk.g_idle_add(on_async_deliver_main, payload);
    }).detach();
}

// ============================================================================
// Cairo + Pango HUD & Overlay Drawing
// ============================================================================

void draw_rounded_rect(cairo_t* cr, double x, double y, double w, double h, double r) {
    const double pi = 3.14159265358979323846;
    r = std::min({r, w * 0.5, h * 0.5});
    g_gtk.cairo_new_sub_path(cr);
    g_gtk.cairo_arc(cr, x + w - r, y + r,     r, -0.5 * pi, 0.0);
    g_gtk.cairo_arc(cr, x + w - r, y + h - r, r, 0.0,       0.5 * pi);
    g_gtk.cairo_arc(cr, x + r,     y + h - r, r, 0.5 * pi,  pi);
    g_gtk.cairo_arc(cr, x + r,     y + r,     r, pi,        1.5 * pi);
    g_gtk.cairo_close_path(cr);
}

void measure_and_draw_text(cairo_t* cr, const char* font_str, const char* text,
                           double x, double y, bool draw, int* out_w = nullptr, int* out_h = nullptr) {
    PangoLayout* layout = g_gtk.pango_cairo_create_layout(cr);
    PangoFontDescription* desc = g_gtk.pango_font_description_from_string(font_str);
    g_gtk.pango_layout_set_font_description(layout, desc);
    g_gtk.pango_layout_set_text(layout, text, -1);
    int tw = 0, th = 0;
    g_gtk.pango_layout_get_pixel_size(layout, &tw, &th);
    if (out_w) *out_w = tw;
    if (out_h) *out_h = th;
    if (draw) {
        g_gtk.cairo_move_to(cr, x, y);
        g_gtk.pango_cairo_show_layout(cr, layout);
    }
    g_gtk.pango_font_description_free(desc);
    g_gtk.g_object_unref(layout);
}

const char* mode_short_label(RenderMode m) {
    switch (m) {
        case RenderMode::SHADED_EDGES: return "Edges";
        case RenderMode::SHADED:       return "Shaded";
        case RenderMode::XRAY:         return "X-Ray";
        case RenderMode::WIREFRAME:    return "Wire";
    }
    return "Edges";
}

void draw_axis_triad(cairo_t* cr, const CameraState& cam, int w, int h) {
    if (w < 180 || h < 140) return;
    const CameraBasis b = compute_camera_basis(cam);
    const double cx = 42.0;
    const double cy = h - 46.0;
    const double len = 24.0;

    struct AxisLine {
        const char* name;
        double wx, wy, wz;
        double r, g, bl;
        double depth;
        double sx, sy;
    };
    AxisLine axes[3] = {
        { "X", 1, 0, 0,  0.95, 0.33, 0.33, 0, 0, 0 },
        { "Y", 0, 1, 0,  0.32, 0.84, 0.45, 0, 0, 0 },
        { "Z", 0, 0, 1,  0.36, 0.62, 0.98, 0, 0, 0 },
    };
    for (auto& a : axes) {
        double rx = a.wx * b.right[0] + a.wy * b.right[1] + a.wz * b.right[2];
        double ry = a.wx * b.up[0]    + a.wy * b.up[1]    + a.wz * b.up[2];
        a.depth   = a.wx * b.eye_dir[0] + a.wy * b.eye_dir[1] + a.wz * b.eye_dir[2];
        a.sx = cx + rx * len;
        a.sy = cy - ry * len;
    }
    // Painter's order back-to-front
    std::sort(std::begin(axes), std::end(axes), [](const AxisLine& a, const AxisLine& b2) {
        return a.depth < b2.depth;
    });

    g_gtk.cairo_save(cr);
    g_gtk.cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
    g_gtk.cairo_set_line_width(cr, 2.2);
    for (const auto& a : axes) {
        g_gtk.cairo_set_source_rgba(cr, a.r, a.g, a.bl, 0.92);
        g_gtk.cairo_move_to(cr, cx, cy);
        g_gtk.cairo_line_to(cr, a.sx, a.sy);
        g_gtk.cairo_stroke(cr);

        int tw = 0, th = 0;
        double lx = cx + (a.sx - cx) * 1.34;
        double ly = cy + (a.sy - cy) * 1.34;
        measure_and_draw_text(cr, "Sans Bold 8.5", a.name, 0, 0, false, &tw, &th);
        measure_and_draw_text(cr, "Sans Bold 8.5", a.name, lx - tw * 0.5, ly - th * 0.5, true);
    }
    g_gtk.cairo_restore(cr);
}

void draw_hud_and_toolbar(ViewerInstance* v, cairo_t* cr, int w, int h) {
    v->buttons.clear();
    const bool dark = v->cam.dark_theme;
    const double panel_r = dark ? 0.08 : 0.98;
    const double panel_g = dark ? 0.10 : 0.99;
    const double panel_b = dark ? 0.14 : 1.00;
    const double panel_a = dark ? 0.72 : 0.82;
    const double txt_r   = dark ? 0.92 : 0.12;
    const double txt_g   = dark ? 0.95 : 0.15;
    const double txt_b   = dark ? 0.98 : 0.20;

    // 1. Loading spinner or Error state
    if (v->loading) {
        auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
            std::chrono::steady_clock::now() - v->load_start_time).count();
        // Avoid flicker for sub-70ms cached loads
        if (elapsed_ms >= 70) {
            const double cx = w * 0.5;
            const double cy = h * 0.5;
            g_gtk.cairo_save(cr);
            g_gtk.cairo_set_line_cap(cr, CAIRO_LINE_CAP_ROUND);
            g_gtk.cairo_set_line_width(cr, 3.5);
            g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.18);
            g_gtk.cairo_arc(cr, cx, cy - 14.0, 18.0, 0.0, 6.2831853);
            g_gtk.cairo_stroke(cr);

            g_gtk.cairo_set_source_rgba(cr, 0.34, 0.68, 0.98, 0.95);
            g_gtk.cairo_arc(cr, cx, cy - 14.0, 18.0, v->spinner_angle, v->spinner_angle + 2.1);
            g_gtk.cairo_stroke(cr);

            std::string msg = "Loading " + v->file_name + "…";
            int tw = 0, th = 0;
            measure_and_draw_text(cr, "Sans 10", msg.c_str(), 0, 0, false, &tw, &th);
            g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.88);
            measure_and_draw_text(cr, "Sans 10", msg.c_str(), cx - tw * 0.5, cy + 16.0, true);
            g_gtk.cairo_restore(cr);
        }
        return;
    }

    if (!v->error_msg.empty()) {
        int tw = 0, th = 0;
        measure_and_draw_text(cr, "Sans Bold 10.5", v->error_msg.c_str(), 0, 0, false, &tw, &th);
        double bx = std::max(12.0, (w - tw) * 0.5 - 14.0);
        double by = (h - th) * 0.5 - 10.0;
        draw_rounded_rect(cr, bx, by, tw + 28.0, th + 20.0, 7.0);
        g_gtk.cairo_set_source_rgba(cr, 0.35, 0.08, 0.10, 0.82);
        g_gtk.cairo_fill(cr);
        g_gtk.cairo_set_source_rgba(cr, 1.0, 0.85, 0.85, 0.96);
        measure_and_draw_text(cr, "Sans Bold 10.5", v->error_msg.c_str(), bx + 14.0, by + 10.0, true);
        return;
    }

    if (!v->cam.show_hud) return;

    // 2. Top-Right Interactive Toolbar Pills (great for Quick View Ctrl+Q!)
    if (w >= 340 && h >= 120) {
        struct BtnSpec { int id; const char* text; };
        BtnSpec specs[] = {
            { ACT_FIT,   "Fit" },
            { ACT_ISO,   "Iso" },
            { ACT_TOP,   "Top" },
            { ACT_FRONT, "Front" },
            { ACT_RIGHT, "Right" },
            { ACT_PROJ,  v->cam.ortho ? "Ortho" : "Persp" },
            { ACT_MODE,  mode_short_label(v->cam.mode) },
            { ACT_UP,    v->cam.z_up ? "Z↑" : "Y↑" },
            { ACT_THEME, dark ? "☀" : "☾" },
        };

        double cur_x = w - 10.0;
        const double top_y = 10.0;
        const int n_specs = static_cast<int>(sizeof(specs) / sizeof(specs[0]));
        // Lay out right-to-left so right margin is crisp, stopping if window is narrow
        for (int i = n_specs - 1; i >= 0; --i) {
            int tw = 0, th = 0;
            measure_and_draw_text(cr, "Sans 8.5", specs[i].text, 0, 0, false, &tw, &th);
            double bw = tw + 13.0;
            double bh = th + 8.0;
            if (cur_x - bw < 180.0 && i < n_specs - 3) break;
            cur_x -= bw;

            bool hovered = (v->hover_btn_id == specs[i].id);
            draw_rounded_rect(cr, cur_x, top_y, bw, bh, 5.0);
            if (hovered) {
                g_gtk.cairo_set_source_rgba(cr, 0.25, 0.52, 0.88, 0.88);
            } else {
                g_gtk.cairo_set_source_rgba(cr, panel_r, panel_g, panel_b, panel_a);
            }
            g_gtk.cairo_fill(cr);

            draw_rounded_rect(cr, cur_x, top_y, bw, bh, 5.0);
            g_gtk.cairo_set_line_width(cr, 1.0);
            g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, hovered ? 0.45 : 0.16);
            g_gtk.cairo_stroke(cr);

            if (hovered) g_gtk.cairo_set_source_rgba(cr, 1.0, 1.0, 1.0, 0.98);
            else         g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.90);
            measure_and_draw_text(cr, "Sans 8.5", specs[i].text, cur_x + 6.5, top_y + 4.0, true);

            v->buttons.push_back(ToolbarButton{specs[i].id, specs[i].text, cur_x, top_y, bw, bh});
            cur_x -= 4.0;
        }
    }

    // 3. Top-Left Model Metadata & Bounding Box Dimensions Badge
    if (!v->mesh.empty() && w >= 220 && h >= 100) {
        const float dx = v->mesh.bbox_max[0] - v->mesh.bbox_min[0];
        const float dy = v->mesh.bbox_max[1] - v->mesh.bbox_min[1];
        const float dz = v->mesh.bbox_max[2] - v->mesh.bbox_min[2];

        char line1[256];
        if (v->mesh.part_count > 1) {
            std::snprintf(line1, sizeof(line1), "%s  ·  %u parts  ·  %u tris",
                          format_badge_label(v->mesh.format, v->file_path),
                          v->mesh.part_count, v->mesh.tri_count());
        } else {
            std::snprintf(line1, sizeof(line1), "%s  ·  %u tris  ·  %u verts",
                          format_badge_label(v->mesh.format, v->file_path),
                          v->mesh.tri_count(), v->mesh.vert_count());
        }

        char line2[256];
        std::snprintf(line2, sizeof(line2), "Size: %.2f × %.2f × %.2f mm", dx, dy, dz);

        int w1 = 0, h1 = 0, w2 = 0, h2 = 0;
        measure_and_draw_text(cr, "Sans Bold 8.5", line1, 0, 0, false, &w1, &h1);
        measure_and_draw_text(cr, "Sans 8.5", line2, 0, 0, false, &w2, &h2);
        double box_w = std::max(w1, w2) + 18.0;
        double box_h = h1 + h2 + 13.0;

        draw_rounded_rect(cr, 10.0, 10.0, box_w, box_h, 6.0);
        g_gtk.cairo_set_source_rgba(cr, panel_r, panel_g, panel_b, panel_a);
        g_gtk.cairo_fill(cr);

        draw_rounded_rect(cr, 10.0, 10.0, box_w, box_h, 6.0);
        g_gtk.cairo_set_line_width(cr, 1.0);
        g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.14);
        g_gtk.cairo_stroke(cr);

        g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.95);
        measure_and_draw_text(cr, "Sans Bold 8.5", line1, 19.0, 15.0, true);
        g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.75);
        measure_and_draw_text(cr, "Sans 8.5", line2, 19.0, 17.0 + h1, true);
    }

    // 4. Bottom-Left 3D XYZ Triad + Bottom Controls Hint
    draw_axis_triad(cr, v->cam, w, h);

    if (w >= 430 && h >= 180) {
        const char* hint = "Drag: orbit  ·  Shift / Mid / Right-drag: pan  ·  Wheel: zoom  ·  Home: fit  ·  W: mode";
        int hw = 0, hh = 0;
        measure_and_draw_text(cr, "Sans 8", hint, 0, 0, false, &hw, &hh);
        double hx = std::max(84.0, (w - hw) * 0.5);
        double hy = h - hh - 10.0;
        if (hx + hw + 10.0 < w) {
            draw_rounded_rect(cr, hx - 8.0, hy - 3.0, hw + 16.0, hh + 6.0, 4.0);
            g_gtk.cairo_set_source_rgba(cr, panel_r, panel_g, panel_b, panel_a * 0.78);
            g_gtk.cairo_fill(cr);
            g_gtk.cairo_set_source_rgba(cr, txt_r, txt_g, txt_b, 0.68);
            measure_and_draw_text(cr, "Sans 8", hint, hx, hy, true);
        }
    }
}

void render_to_cairo(ViewerInstance* v, cairo_t* cr, int w, int h) {
    if (w <= 1 || h <= 1) return;

    int target_ssaa = (v->dragging || v->loading || v->mesh.empty()) ? 1 : 2;
    // Cap 2x SSAA on huge >250k triangle models so redraw stays snappy
    if (v->mesh.tri_count() > 250000u) target_ssaa = 1;

    if (!v->cached_surface || v->cached_w != w || v->cached_h != h) {
        if (v->cached_surface) {
            g_gtk.cairo_surface_destroy(v->cached_surface);
        }
        v->cached_surface = g_gtk.cairo_image_surface_create(CAIRO_FORMAT_ARGB32, w, h);
        v->cached_w = w;
        v->cached_h = h;
        v->scene_dirty = true;
    }

    if (v->scene_dirty || v->cached_ssaa < target_ssaa) {
        g_gtk.cairo_surface_flush(v->cached_surface);
        unsigned char* pixels = g_gtk.cairo_image_surface_get_data(v->cached_surface);
        int stride = g_gtk.cairo_image_surface_get_stride(v->cached_surface);
        v->renderer.render(v->mesh, v->cam, w, h, pixels, stride, target_ssaa);
        g_gtk.cairo_surface_mark_dirty(v->cached_surface);
        v->cached_ssaa = target_ssaa;
        v->scene_dirty = false;
    }

    g_gtk.cairo_set_source_surface(cr, v->cached_surface, 0.0, 0.0);
    g_gtk.cairo_paint(cr);

    draw_hud_and_toolbar(v, cr, w, h);
}

// ============================================================================
// Actions & GTK Event Callbacks
// ============================================================================

void apply_toolbar_action(ViewerInstance* v, int action_id, bool ctrl_held = false) {
    constexpr float PI = 3.1415926535f;
    switch (action_id) {
        case ACT_FIT:
            v->cam.reset_fit();
            break;
        case ACT_ISO:
            v->cam.yaw   = v->cam.z_up ? -0.78539816f : -0.78539816f;
            v->cam.pitch =  0.61547971f;
            v->cam.pan_x =  0.0f;
            v->cam.pan_y =  0.0f;
            break;
        case ACT_TOP:
            if (v->cam.z_up) {
                v->cam.yaw   = -0.5f * PI;
                v->cam.pitch = ctrl_held ? -0.5f * PI : 0.5f * PI;
            } else {
                v->cam.yaw   = 0.0f;
                v->cam.pitch = ctrl_held ? -0.5f * PI : 0.5f * PI;
            }
            v->cam.pan_x = v->cam.pan_y = 0.0f;
            break;
        case ACT_FRONT:
            if (v->cam.z_up) {
                v->cam.yaw   = ctrl_held ? (0.5f * PI) : (-0.5f * PI);
                v->cam.pitch = 0.0f;
            } else {
                v->cam.yaw   = ctrl_held ? PI : 0.0f;
                v->cam.pitch = 0.0f;
            }
            v->cam.pan_x = v->cam.pan_y = 0.0f;
            break;
        case ACT_RIGHT:
            if (v->cam.z_up) {
                v->cam.yaw   = ctrl_held ? PI : 0.0f;
                v->cam.pitch = 0.0f;
            } else {
                v->cam.yaw   = ctrl_held ? (0.5f * PI) : (-0.5f * PI);
                v->cam.pitch = 0.0f;
            }
            v->cam.pan_x = v->cam.pan_y = 0.0f;
            break;
        case ACT_PROJ:
            v->cam.ortho = !v->cam.ortho;
            break;
        case ACT_MODE:
            v->cam.mode = static_cast<RenderMode>((static_cast<int>(v->cam.mode) + 1) % 4);
            break;
        case ACT_UP:
            v->cam.z_up = !v->cam.z_up;
            v->cam.yaw = -0.78539816f;
            v->cam.pitch = 0.61547971f;
            v->cam.pan_x = v->cam.pan_y = 0.0f;
            break;
        case ACT_THEME:
            v->cam.dark_theme = !v->cam.dark_theme;
            break;
        default:
            return;
    }
    invalidate_scene(v, false);
}

int hit_test_toolbar(const ViewerInstance* v, double x, double y) {
    for (const auto& b : v->buttons) {
        if (x >= b.x && x <= b.x + b.w && y >= b.y && y <= b.y + b.h) {
            return b.id;
        }
    }
    return 0;
}

gboolean on_expose_gtk2(GtkWidget* widget, void* /*event*/, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    GdkWindow* win = g_gtk.gtk_widget_get_window(widget);
    if (!win) return 0;
    GtkAllocation alloc{};
    g_gtk.gtk_widget_get_allocation(widget, &alloc);
    cairo_t* cr = g_gtk.gdk_cairo_create(win);
    if (cr) {
        render_to_cairo(v, cr, alloc.width, alloc.height);
        g_gtk.cairo_destroy(cr);
    }
    return 1;
}

gboolean on_draw_gtk3(GtkWidget* widget, cairo_t* cr, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    GtkAllocation alloc{};
    g_gtk.gtk_widget_get_allocation(widget, &alloc);
    render_to_cairo(v, cr, alloc.width, alloc.height);
    return 1;
}

gboolean on_button_press(GtkWidget* widget, void* event, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    gdouble ex = 0.0, ey = 0.0;
    guint state = 0;
    guint button = 1;
    int ev_type = 0;

    g_gtk.gdk_event_get_coords(event, &ex, &ey);
    g_gtk.gdk_event_get_state(event, &state);
    if (g_gtk.is_gtk3 && g_gtk.gdk_event_get_button) {
        g_gtk.gdk_event_get_button(event, &button);
        if (g_gtk.gdk_event_get_event_type) ev_type = g_gtk.gdk_event_get_event_type(event);
    } else {
        auto* eb = static_cast<const GdkEventButtonGtk2*>(event);
        button = eb->button;
        ev_type = eb->type;
    }

    if (button == 1 && ev_type != GDK_2BUTTON_PRESS) {
        int hit = hit_test_toolbar(v, ex, ey);
        if (hit != 0) {
            apply_toolbar_action(v, hit, (state & GDK_CONTROL_MASK) != 0);
            return 1;
        }
    }

    if (button == 1 && ev_type == GDK_2BUTTON_PRESS) {
        v->cam.reset_fit();
        invalidate_scene(v, false);
        return 1;
    }

    v->dragging = true;
    v->last_mx = ex;
    v->last_my = ey;
    if (button == 2 || button == 3 || (button == 1 && (state & GDK_SHIFT_MASK))) {
        v->drag_mode = 2; // pan
    } else {
        v->drag_mode = 1; // orbit
    }
    // Only grab focus when clicked if allowed; harmless in Lister and lets keys work!
    g_gtk.gtk_widget_grab_focus(widget);
    return 1;
}

gboolean on_button_release(GtkWidget* /*widget*/, void* /*event*/, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    if (v->dragging) {
        v->dragging = false;
        v->drag_mode = 0;
        schedule_ssaa_refine(v);
    }
    return 1;
}

gboolean on_motion_notify(GtkWidget* widget, void* event, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    gdouble ex = 0.0, ey = 0.0;
    guint state = 0;
    g_gtk.gdk_event_get_coords(event, &ex, &ey);
    g_gtk.gdk_event_get_state(event, &state);

    if (!v->dragging) {
        int hit = hit_test_toolbar(v, ex, ey);
        if (hit != v->hover_btn_id) {
            v->hover_btn_id = hit;
            g_gtk.gtk_widget_queue_draw(widget);
        }
        return 0;
    }

    // If mouse button released outside window, recover cleanly
    if ((state & (GDK_BUTTON1_MASK | GDK_BUTTON2_MASK | GDK_BUTTON3_MASK)) == 0) {
        v->dragging = false;
        v->drag_mode = 0;
        schedule_ssaa_refine(v);
        return 0;
    }

    double dx = ex - v->last_mx;
    double dy = ey - v->last_my;
    v->last_mx = ex;
    v->last_my = ey;

    GtkAllocation alloc{};
    g_gtk.gtk_widget_get_allocation(widget, &alloc);
    int h = std::max(64, alloc.height);

    if (v->drag_mode == 1) {
        constexpr float HALF_PI = 1.57079632f;
        v->cam.yaw   -= static_cast<float>(dx) * 0.0085f;
        v->cam.pitch += static_cast<float>(dy) * 0.0085f;
        v->cam.pitch  = std::clamp(v->cam.pitch, -HALF_PI, HALF_PI);
        invalidate_scene(v, true);
    } else if (v->drag_mode == 2 && !v->mesh.empty()) {
        float bx = v->mesh.bbox_max[0] - v->mesh.bbox_min[0];
        float by = v->mesh.bbox_max[1] - v->mesh.bbox_min[1];
        float bz = v->mesh.bbox_max[2] - v->mesh.bbox_min[2];
        float radius = std::max(1e-4f, 0.5f * std::sqrt(bx * bx + by * by + bz * bz));
        float world_per_px = (2.36f * radius / std::max(0.02f, v->cam.zoom)) / static_cast<float>(h);
        v->cam.pan_x += static_cast<float>(dx) * world_per_px;
        v->cam.pan_y -= static_cast<float>(dy) * world_per_px;
        invalidate_scene(v, true);
    }
    return 1;
}

gboolean on_scroll(GtkWidget* /*widget*/, void* event, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    int dir = GDK_SCROLL_UP;
    gdouble sdx = 0.0, sdy = 0.0;

    if (g_gtk.is_gtk3 && g_gtk.gdk_event_get_scroll_direction) {
        if (!g_gtk.gdk_event_get_scroll_direction(event, &dir)) {
            dir = GDK_SCROLL_SMOOTH;
        }
        if (dir == GDK_SCROLL_SMOOTH && g_gtk.gdk_event_get_scroll_deltas) {
            g_gtk.gdk_event_get_scroll_deltas(event, &sdx, &sdy);
        }
    } else {
        auto* es = static_cast<const GdkEventScrollGtk2*>(event);
        dir = es->direction;
    }

    float factor = 1.0f;
    if (dir == GDK_SCROLL_UP) factor = 1.16f;
    else if (dir == GDK_SCROLL_DOWN) factor = 1.0f / 1.16f;
    else if (dir == GDK_SCROLL_SMOOTH && std::fabs(sdy) > 1e-4) {
        factor = std::pow(1.16f, static_cast<float>(-sdy));
    }

    if (factor != 1.0f) {
        v->cam.zoom = std::clamp(v->cam.zoom * factor, 0.04f, 150.0f);
        invalidate_scene(v, true);
        return 1;
    }
    return 0;
}

gboolean on_key_press(GtkWidget* /*widget*/, void* event, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    guint keyval = 0;
    guint state = 0;
    g_gtk.gdk_event_get_state(event, &state);
    if (g_gtk.is_gtk3 && g_gtk.gdk_event_get_keyval) {
        g_gtk.gdk_event_get_keyval(event, &keyval);
    } else {
        keyval = static_cast<const GdkEventKeyGtk2*>(event)->keyval;
    }

    const bool ctrl = (state & GDK_CONTROL_MASK) != 0;
    switch (keyval) {
        case 0xFF50: // Home
        case 'f': case 'F':
        case 'r': case 'R':
            apply_toolbar_action(v, ACT_FIT);
            return 1;
        case '0': case 0xFFB0:
            apply_toolbar_action(v, ACT_ISO, ctrl);
            return 1;
        case '1': case 0xFFB1:
            apply_toolbar_action(v, ACT_FRONT, ctrl);
            return 1;
        case '3': case 0xFFB3:
            apply_toolbar_action(v, ACT_RIGHT, ctrl);
            return 1;
        case '7': case 0xFFB7:
            apply_toolbar_action(v, ACT_TOP, ctrl);
            return 1;
        case '5': case 0xFFB5:
        case 'p': case 'P':
            apply_toolbar_action(v, ACT_PROJ);
            return 1;
        case 'w': case 'W':
            apply_toolbar_action(v, ACT_MODE);
            return 1;
        case 'e': case 'E':
            v->cam.mode = (v->cam.mode == RenderMode::SHADED_EDGES)
                          ? RenderMode::SHADED
                          : RenderMode::SHADED_EDGES;
            invalidate_scene(v, false);
            return 1;
        case 'u': case 'U':
            apply_toolbar_action(v, ACT_UP);
            return 1;
        case 'b': case 'B':
            apply_toolbar_action(v, ACT_THEME);
            return 1;
        case 'i': case 'I':
            v->cam.show_hud = !v->cam.show_hud;
            g_gtk.gtk_widget_queue_draw(v->widget);
            return 1;
        case '+': case '=': case 0xFFAB:
            v->cam.zoom = std::clamp(v->cam.zoom * 1.2f, 0.04f, 150.0f);
            invalidate_scene(v, false);
            return 1;
        case '-': case '_': case 0xFFAD:
            v->cam.zoom = std::clamp(v->cam.zoom / 1.2f, 0.04f, 150.0f);
            invalidate_scene(v, false);
            return 1;
        default:
            break;
    }
    return 0; // let unhandled keys (Esc, Q, N, P, Tab) propagate to Double Commander!
}

void on_widget_destroy(GtkWidget* widget, gpointer data) {
    auto* v = static_cast<ViewerInstance*>(data);
    {
        std::lock_guard<std::mutex> lk(g_live_mtx);
        g_live_widgets.erase(widget);
    }
    delete v;
}

void copy_view_to_clipboard(ViewerInstance* v) {
    if (!v || !v->cached_surface || !g_gtk.gtk_clipboard_get ||
        !g_gtk.gtk_clipboard_set_image || !g_gtk.gdk_pixbuf_new_from_data ||
        !g_gtk.gdk_atom_intern_static_string) {
        return;
    }
    g_gtk.cairo_surface_flush(v->cached_surface);
    const int w = g_gtk.cairo_image_surface_get_width(v->cached_surface);
    const int h = g_gtk.cairo_image_surface_get_height(v->cached_surface);
    const int src_stride = g_gtk.cairo_image_surface_get_stride(v->cached_surface);
    const unsigned char* src = g_gtk.cairo_image_surface_get_data(v->cached_surface);
    if (w <= 0 || h <= 0 || !src) return;

    const int dst_stride = w * 4;
    auto* rgba = static_cast<guchar*>(std::malloc(static_cast<size_t>(dst_stride) * h));
    if (!rgba) return;

    // Convert Cairo ARGB32 (native BGRA) -> GdkPixbuf RGBA
    for (int y = 0; y < h; ++y) {
        const uint32_t* srow = reinterpret_cast<const uint32_t*>(src + static_cast<size_t>(y) * src_stride);
        guchar* drow = rgba + static_cast<size_t>(y) * dst_stride;
        for (int x = 0; x < w; ++x) {
            uint32_t px = srow[x];
            drow[x * 4 + 0] = static_cast<guchar>((px >> 16) & 0xFFu);
            drow[x * 4 + 1] = static_cast<guchar>((px >> 8) & 0xFFu);
            drow[x * 4 + 2] = static_cast<guchar>(px & 0xFFu);
            drow[x * 4 + 3] = 255;
        }
    }

    auto free_buf = [](guchar* pixels, gpointer) { std::free(pixels); };
    GdkPixbuf* pb = g_gtk.gdk_pixbuf_new_from_data(
        rgba, GDK_COLORSPACE_RGB, 1, 8, w, h, dst_stride, free_buf, nullptr);
    if (pb) {
        GdkAtom clip_atom = g_gtk.gdk_atom_intern_static_string("CLIPBOARD");
        GtkClipboard* cb = g_gtk.gtk_clipboard_get(clip_atom);
        if (cb) g_gtk.gtk_clipboard_set_image(cb, pb);
        g_gtk.g_object_unref(pb);
    } else {
        std::free(rgba);
    }
}

__attribute__((destructor))
void on_library_unload() {
    shutdown_step_worker();
}

} // namespace

// ============================================================================
// Exported Double Commander WLX Plugin Entry Points
// ============================================================================

extern "C" {

WLX_EXPORT void DCPCALL ListGetDetectString(char* DetectString, int maxlen) {
    if (!DetectString || maxlen <= 0) return;
    std::snprintf(DetectString, static_cast<size_t>(maxlen),
                  "EXT=\"STEP\" | EXT=\"STP\" | EXT=\"P21\" | EXT=\"STL\"");
}

WLX_EXPORT void DCPCALL ListSetDefaultParams(ListDefaultParamStruct* /*dps*/) {
    // Settings are kept interactive in-viewport; reserved for future INI persistence.
}

WLX_EXPORT HWND DCPCALL ListLoad(HWND ParentWin, char* FileToLoad, int ShowFlags) {
    if (!ParentWin || !FileToLoad || !*FileToLoad) return nullptr;
    if (!g_gtk.init(ParentWin)) return nullptr;

    std::string ext = ext_lower(FileToLoad);
    if (ext != "step" && ext != "stp" && ext != "p21" && ext != "stl" &&
        ext != "igs" && ext != "iges" && ext != "brep" && ext != "brp") {
        return nullptr;
    }

    GtkWidget* area = g_gtk.gtk_drawing_area_new();
    if (!area) return nullptr;

    if (g_gtk.is_gtk3) {
        if (g_gtk.gtk_widget_set_hexpand) g_gtk.gtk_widget_set_hexpand(area, 1);
        if (g_gtk.gtk_widget_set_vexpand) g_gtk.gtk_widget_set_vexpand(area, 1);
    }

    g_gtk.gtk_widget_set_can_focus(area, 1);
    g_gtk.gtk_widget_add_events(area,
        GDK_EXPOSURE_MASK |
        GDK_BUTTON_PRESS_MASK |
        GDK_BUTTON_RELEASE_MASK |
        GDK_POINTER_MOTION_MASK |
        GDK_BUTTON_MOTION_MASK |
        GDK_SCROLL_MASK |
        GDK_KEY_PRESS_MASK |
        GDK_STRUCTURE_MASK);

    auto* view = new ViewerInstance();
    view->widget = area;
    view->plugin_dir = get_plugin_directory();
    g_gtk.g_object_set_data(area, "wlx-step-stl-view", view);

    {
        std::lock_guard<std::mutex> lk(g_live_mtx);
        g_live_widgets.insert(area);
    }

    if (g_gtk.is_gtk3) {
        g_gtk.g_signal_connect_data(area, "draw",
            reinterpret_cast<GCallback>(on_draw_gtk3), view, nullptr, 0);
    } else {
        g_gtk.g_signal_connect_data(area, "expose-event",
            reinterpret_cast<GCallback>(on_expose_gtk2), view, nullptr, 0);
    }
    g_gtk.g_signal_connect_data(area, "button-press-event",
        reinterpret_cast<GCallback>(on_button_press), view, nullptr, 0);
    g_gtk.g_signal_connect_data(area, "button-release-event",
        reinterpret_cast<GCallback>(on_button_release), view, nullptr, 0);
    g_gtk.g_signal_connect_data(area, "motion-notify-event",
        reinterpret_cast<GCallback>(on_motion_notify), view, nullptr, 0);
    g_gtk.g_signal_connect_data(area, "scroll-event",
        reinterpret_cast<GCallback>(on_scroll), view, nullptr, 0);
    g_gtk.g_signal_connect_data(area, "key-press-event",
        reinterpret_cast<GCallback>(on_key_press), view, nullptr, 0);
    g_gtk.g_signal_connect_data(area, "destroy",
        reinterpret_cast<GCallback>(on_widget_destroy), view, nullptr, 0);

    g_gtk.gtk_container_add(reinterpret_cast<GtkContainer*>(ParentWin), area);
    g_gtk.gtk_widget_show(area);

    start_file_load(view, FileToLoad, ShowFlags);
    return reinterpret_cast<HWND>(area);
}

WLX_EXPORT int DCPCALL ListLoadNext(HWND /*ParentWin*/, HWND PluginWin, char* FileToLoad, int ShowFlags) {
    if (!PluginWin || !FileToLoad || !*FileToLoad) return LISTPLUGIN_ERROR;
    {
        std::lock_guard<std::mutex> lk(g_live_mtx);
        if (g_live_widgets.find(PluginWin) == g_live_widgets.end()) {
            return LISTPLUGIN_ERROR;
        }
    }
    auto* area = static_cast<GtkWidget*>(PluginWin);
    auto* view = static_cast<ViewerInstance*>(g_gtk.g_object_get_data(area, "wlx-step-stl-view"));
    if (!view) return LISTPLUGIN_ERROR;

    std::string ext = ext_lower(FileToLoad);
    if (ext != "step" && ext != "stp" && ext != "p21" && ext != "stl" &&
        ext != "igs" && ext != "iges" && ext != "brep" && ext != "brp") {
        return LISTPLUGIN_ERROR;
    }

    start_file_load(view, FileToLoad, ShowFlags);
    return LISTPLUGIN_OK;
}

WLX_EXPORT void DCPCALL ListCloseWindow(HWND ListWin) {
    if (!ListWin) return;
    bool is_live = false;
    {
        std::lock_guard<std::mutex> lk(g_live_mtx);
        is_live = (g_live_widgets.find(ListWin) != g_live_widgets.end());
    }
    if (is_live && g_gtk.ok && g_gtk.gtk_widget_destroy) {
        g_gtk.gtk_widget_destroy(static_cast<GtkWidget*>(ListWin));
    }
}

WLX_EXPORT int DCPCALL ListSendCommand(HWND ListWin, int Command, int Parameter) {
    if (!ListWin) return LISTPLUGIN_ERROR;
    {
        std::lock_guard<std::mutex> lk(g_live_mtx);
        if (g_live_widgets.find(ListWin) == g_live_widgets.end()) {
            return LISTPLUGIN_ERROR;
        }
    }
    auto* area = static_cast<GtkWidget*>(ListWin);
    auto* view = static_cast<ViewerInstance*>(g_gtk.g_object_get_data(area, "wlx-step-stl-view"));
    if (!view) return LISTPLUGIN_ERROR;

    if (Command == lc_copy) {
        copy_view_to_clipboard(view);
        return LISTPLUGIN_OK;
    }
    if (Command == lc_newparams) {
        if (Parameter & lcp_fittowindow) {
            view->cam.reset_fit();
            invalidate_scene(view, false);
        }
        return LISTPLUGIN_OK;
    }
    return LISTPLUGIN_ERROR;
}

} // extern "C"
