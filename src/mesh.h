#ifndef WLX_STEP_STL_MESH_H
#define WLX_STEP_STL_MESH_H

#include <cstdint>
#include <string>
#include <vector>

enum class ModelFormat : uint32_t {
    UNKNOWN     = 0,
    STL_BINARY  = 1,
    STL_ASCII   = 2,
    STEP_OCCT   = 3,
    STEP_NATIVE = 4,
};

struct MeshData {
    ModelFormat format = ModelFormat::UNKNOWN;
    uint32_t part_count = 0;

    // 3 floats per vertex
    std::vector<float> positions;
    std::vector<float> normals;

    // 3 vertex indices per triangle
    std::vector<uint32_t> indices;

    // 1 packed ARGB color (0xFFRRGGBB) per triangle
    std::vector<uint32_t> tri_colors;

    // 2 vertex indices per sharp / B-Rep feature edge
    std::vector<uint32_t> edges;

    float bbox_min[3] = {0.0f, 0.0f, 0.0f};
    float bbox_max[3] = {0.0f, 0.0f, 0.0f};

    uint32_t vert_count() const { return static_cast<uint32_t>(positions.size() / 3); }
    uint32_t tri_count()  const { return static_cast<uint32_t>(indices.size() / 3); }
    uint32_t edge_count() const { return static_cast<uint32_t>(edges.size() / 2); }
    bool empty() const { return indices.empty() && edges.empty(); }
};

// Load any supported CAD/mesh file (.stl, .step, .stp, .p21, .igs, .iges, .brep).
// plugin_dir is the directory containing step_stl_viewer.wlx and step_worker.js.
bool load_cad_file(const std::string& path,
                   const std::string& plugin_dir,
                   MeshData& out_mesh,
                   std::string& out_error);

// Shutdown persistent background STEP worker (called on plugin unload).
void shutdown_step_worker();

#endif /* WLX_STEP_STL_MESH_H */
