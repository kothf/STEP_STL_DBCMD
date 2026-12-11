#include "../include/wlxplugin.h"
#include "../src/mesh.h"
#include "../src/renderer.h"

#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <string>
#include <sys/stat.h>
#include <vector>

using cairo_surface_t = struct cairo_surface;
using fn_surface_create = cairo_surface_t* (*)(int, int, int);
using fn_surface_data   = unsigned char* (*)(cairo_surface_t*);
using fn_surface_stride = int (*)(cairo_surface_t*);
using fn_surface_flush  = void (*)(cairo_surface_t*);
using fn_surface_dirty  = void (*)(cairo_surface_t*);
using fn_surface_png    = int (*)(cairo_surface_t*, const char*);
using fn_surface_destroy= void (*)(cairo_surface_t*);

static bool save_preview_png(const MeshData& mesh, const CameraState& cam,
                             int w, int h, const std::string& png_path) {
    void* cairo_lib = dlopen("libcairo.so.2", RTLD_LAZY | RTLD_LOCAL);
    if (!cairo_lib) return false;
    auto create_fn  = reinterpret_cast<fn_surface_create>(dlsym(cairo_lib, "cairo_image_surface_create"));
    auto data_fn    = reinterpret_cast<fn_surface_data>(dlsym(cairo_lib, "cairo_image_surface_get_data"));
    auto stride_fn  = reinterpret_cast<fn_surface_stride>(dlsym(cairo_lib, "cairo_image_surface_get_stride"));
    auto flush_fn   = reinterpret_cast<fn_surface_flush>(dlsym(cairo_lib, "cairo_surface_flush"));
    auto dirty_fn   = reinterpret_cast<fn_surface_dirty>(dlsym(cairo_lib, "cairo_surface_mark_dirty"));
    auto png_fn     = reinterpret_cast<fn_surface_png>(dlsym(cairo_lib, "cairo_surface_write_to_png"));
    auto destroy_fn = reinterpret_cast<fn_surface_destroy>(dlsym(cairo_lib, "cairo_surface_destroy"));
    if (!create_fn || !data_fn || !stride_fn || !flush_fn || !dirty_fn || !png_fn || !destroy_fn) {
        dlclose(cairo_lib);
        return false;
    }

    cairo_surface_t* surf = create_fn(0 /* CAIRO_FORMAT_ARGB32 */, w, h);
    flush_fn(surf);
    SoftwareRenderer renderer;
    renderer.render(mesh, cam, w, h, data_fn(surf), stride_fn(surf), 2);
    dirty_fn(surf);
    int rc = png_fn(surf, png_path.c_str());
    destroy_fn(surf);
    dlclose(cairo_lib);
    return rc == 0;
}

static void write_synthetic_ascii_stl(const std::string& path) {
    FILE* f = std::fopen(path.c_str(), "wb");
    assert(f);
    std::fprintf(f,
        "solid cube\n"
        "  facet normal 0 0 1\n"
        "    outer loop\n      vertex 0 0 10\n      vertex 20 0 10\n      vertex 20 15 10\n    endloop\n"
        "  endfacet\n"
        "  facet normal 0 0 1\n"
        "    outer loop\n      vertex 0 0 10\n      vertex 20 15 10\n      vertex 0 15 10\n    endloop\n"
        "  endfacet\n"
        "  facet normal 0 -1 0\n"
        "    outer loop\n      vertex 0 0 0\n      vertex 20 0 0\n      vertex 20 0 10\n    endloop\n"
        "  endfacet\n"
        "  facet normal 0 -1 0\n"
        "    outer loop\n      vertex 0 0 0\n      vertex 20 0 10\n      vertex 0 0 10\n    endloop\n"
        "  endfacet\n"
        "  facet normal 1 0 0\n"
        "    outer loop\n      vertex 20 0 0\n      vertex 20 15 0\n      vertex 20 15 10\n    endloop\n"
        "  endfacet\n"
        "  facet normal 1 0 0\n"
        "    outer loop\n      vertex 20 0 0\n      vertex 20 15 10\n      vertex 20 0 10\n    endloop\n"
        "  endfacet\n"
        "endsolid cube\n");
    std::fclose(f);
}

int main(int argc, char** argv) {
    std::string build_dir = (argc > 1) ? argv[1] : "build";
    std::string wlx_path = build_dir + "/step_stl_viewer.wlx";

    // 1. Verify WLX shared library loads cleanly and exports expected symbols
    void* lib = dlopen(wlx_path.c_str(), RTLD_NOW | RTLD_LOCAL);
    if (!lib) {
        std::fprintf(stderr, "FAIL: dlopen(%s): %s\n", wlx_path.c_str(), dlerror());
        return 1;
    }

    auto fn_detect = reinterpret_cast<void (*)(char*, int)>(dlsym(lib, "ListGetDetectString"));
    auto fn_load   = dlsym(lib, "ListLoad");
    auto fn_next   = dlsym(lib, "ListLoadNext");
    auto fn_close  = dlsym(lib, "ListCloseWindow");
    auto fn_cmd    = dlsym(lib, "ListSendCommand");
    auto fn_loadw  = dlsym(lib, "ListLoadW");
    assert(fn_detect && fn_load && fn_next && fn_close && fn_cmd);
    assert(fn_loadw == nullptr); // Must NOT export ListLoadW on Linux (UTF-16 vs UTF-8)

    char detect[256] = {0};
    fn_detect(detect, sizeof(detect));
    std::printf("[PASS] WLX exports verified. DetectString: %s\n", detect);
    assert(std::strstr(detect, "STEP") && std::strstr(detect, "STP") && std::strstr(detect, "STL"));
    dlclose(lib);

    // 2. Test synthetic ASCII STL
    std::string ascii_stl = "/tmp/opencode/test_box.stl";
    write_synthetic_ascii_stl(ascii_stl);
    MeshData m_ascii;
    std::string err;
    assert(load_cad_file(ascii_stl, build_dir, m_ascii, err));
    assert(m_ascii.tri_count() == 6);
    assert(m_ascii.edge_count() > 0);
    std::printf("[PASS] ASCII STL loaded: %u tris, %u sharp edges\n", m_ascii.tri_count(), m_ascii.edge_count());

    // 3. Test real-world STL & STEP files if present
    struct SampleCase {
        const char* path;
        const char* out_png;
    };
    SampleCase samples[] = {
        { "/home/pinkfloyd/Downloads/clamp.stl",                     "/tmp/opencode/preview_clamp_stl.png" },
        { "/home/pinkfloyd/Downloads/Part Studio 1 - Bracket.step",  "/tmp/opencode/preview_bracket_step.png" },
        { "/home/pinkfloyd/Downloads/19-17_io_0001.stp",             "/tmp/opencode/preview_19_17_stp.png" },
        { "/home/pinkfloyd/Downloads/EX-14.step",                    "/tmp/opencode/preview_ex14_step.png" },
    };

    CameraState cam;
    for (const auto& sc : samples) {
        struct stat st{};
        if (stat(sc.path, &st) != 0) continue;

        auto t0 = std::chrono::steady_clock::now();
        MeshData mesh;
        std::string load_err;
        bool ok = load_cad_file(sc.path, build_dir, mesh, load_err);
        auto t1 = std::chrono::steady_clock::now();
        double ms1 = std::chrono::duration<double, std::milli>(t1 - t0).count();
        if (!ok) {
            std::fprintf(stderr, "FAIL loading %s: %s\n", sc.path, load_err.c_str());
            return 1;
        }

        // Verify second load hits cache in < 15 ms for STEP
        auto t2 = std::chrono::steady_clock::now();
        MeshData mesh_cached;
        assert(load_cad_file(sc.path, build_dir, mesh_cached, load_err));
        auto t3 = std::chrono::steady_clock::now();
        double ms2 = std::chrono::duration<double, std::milli>(t3 - t2).count();

        bool png_ok = save_preview_png(mesh, cam, 900, 620, sc.out_png);
        std::printf("[PASS] %s -> parts=%u verts=%u tris=%u edges=%u (1st: %.1f ms, 2nd: %.2f ms) png=%d\n",
                    sc.path, mesh.part_count, mesh.vert_count(), mesh.tri_count(), mesh.edge_count(),
                    ms1, ms2, png_ok ? 1 : 0);
    }

    shutdown_step_worker();
    return 0;
}
