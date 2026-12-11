#include "mesh.h"

#include <algorithm>
#include <cctype>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <poll.h>
#include <signal.h>
#include <sys/prctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/types.h>
#include <sys/wait.h>
#include <unistd.h>
#include <unordered_map>

namespace {

constexpr uint32_t DEFAULT_STL_COLOR  = 0xFF90B4D8u; // crisp CAD steel blue
constexpr uint32_t DEFAULT_STEP_COLOR = 0xFFB0BECDu; // sleek CAD grey-blue
constexpr float    CREASE_COS         = 0.81915204f; // cos(35 deg)

#pragma pack(push, 1)
struct BinaryMeshHeader {
    char     magic[8]; // "WLX3DM02"
    uint32_t format_kind;
    uint32_t part_count;
    uint32_t vert_count;
    uint32_t tri_count;
    uint32_t edge_count;
    float    bbox_min[3];
    float    bbox_max[3];
    uint32_t reserved[3];
};
#pragma pack(pop)

static_assert(sizeof(BinaryMeshHeader) == 64, "BinaryMeshHeader must be 64 bytes");

std::string to_lower_ext(const std::string& path) {
    auto dot = path.find_last_of('.');
    if (dot == std::string::npos) return "";
    std::string ext = path.substr(dot + 1);
    for (char& c : ext) c = static_cast<char>(std::tolower(static_cast<unsigned char>(c)));
    return ext;
}

bool read_wlx_mesh_file(const std::string& mesh_path, MeshData& out, std::string& err) {
    FILE* fp = std::fopen(mesh_path.c_str(), "rb");
    if (!fp) {
        err = "Failed to open cached mesh file.";
        return false;
    }
    BinaryMeshHeader hdr{};
    if (std::fread(&hdr, sizeof(hdr), 1, fp) != 1 || std::memcmp(hdr.magic, "WLX3DM02", 8) != 0) {
        std::fclose(fp);
        err = "Invalid mesh cache header.";
        return false;
    }
    if (hdr.vert_count == 0 || (hdr.tri_count == 0 && hdr.edge_count == 0) ||
        hdr.vert_count > 50000000u || hdr.tri_count > 50000000u) {
        std::fclose(fp);
        err = "Invalid geometry counts in mesh cache.";
        return false;
    }

    out.format = static_cast<ModelFormat>(hdr.format_kind);
    out.part_count = hdr.part_count;
    std::memcpy(out.bbox_min, hdr.bbox_min, sizeof(out.bbox_min));
    std::memcpy(out.bbox_max, hdr.bbox_max, sizeof(out.bbox_max));

    out.positions.resize(static_cast<size_t>(hdr.vert_count) * 3);
    out.normals.resize(static_cast<size_t>(hdr.vert_count) * 3);
    out.indices.resize(static_cast<size_t>(hdr.tri_count) * 3);
    out.tri_colors.resize(hdr.tri_count);
    out.edges.resize(static_cast<size_t>(hdr.edge_count) * 2);

    bool ok = true;
    if (hdr.vert_count > 0) {
        ok = ok && (std::fread(out.positions.data(), sizeof(float) * 3, hdr.vert_count, fp) == hdr.vert_count);
        ok = ok && (std::fread(out.normals.data(), sizeof(float) * 3, hdr.vert_count, fp) == hdr.vert_count);
    }
    if (hdr.tri_count > 0) {
        ok = ok && (std::fread(out.indices.data(), sizeof(uint32_t) * 3, hdr.tri_count, fp) == hdr.tri_count);
        ok = ok && (std::fread(out.tri_colors.data(), sizeof(uint32_t), hdr.tri_count, fp) == hdr.tri_count);
    }
    if (hdr.edge_count > 0) {
        ok = ok && (std::fread(out.edges.data(), sizeof(uint32_t) * 2, hdr.edge_count, fp) == hdr.edge_count);
    }
    std::fclose(fp);
    if (!ok) {
        err = "Truncated mesh cache file.";
        return false;
    }
    return true;
}

// ============================================================================
// STL Loader (Binary + ASCII) with crease-angle normal smoothing & sharp edges
// ============================================================================

struct QuantKey {
    int32_t x, y, z;
    bool operator==(const QuantKey& o) const { return x == o.x && y == o.y && z == o.z; }
};

struct QuantKeyHash {
    size_t operator()(const QuantKey& k) const noexcept {
        uint64_t h = static_cast<uint32_t>(k.x) * 73856093u;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.y)) * 19349663u;
        h ^= static_cast<uint64_t>(static_cast<uint32_t>(k.z)) * 83492791u;
        return static_cast<size_t>(h);
    }
};

struct RawTri {
    float v[3][3];
    uint32_t color;
};

void build_mesh_from_raw_tris(const std::vector<RawTri>& raw_tris,
                              ModelFormat fmt,
                              uint32_t part_count,
                              MeshData& out) {
    out = MeshData{};
    out.format = fmt;
    out.part_count = part_count;
    if (raw_tris.empty()) return;

    float min_x = 1e30f, min_y = 1e30f, min_z = 1e30f;
    float max_x = -1e30f, max_y = -1e30f, max_z = -1e30f;
    for (const auto& rt : raw_tris) {
        for (int k = 0; k < 3; ++k) {
            min_x = std::min(min_x, rt.v[k][0]);
            min_y = std::min(min_y, rt.v[k][1]);
            min_z = std::min(min_z, rt.v[k][2]);
            max_x = std::max(max_x, rt.v[k][0]);
            max_y = std::max(max_y, rt.v[k][1]);
            max_z = std::max(max_z, rt.v[k][2]);
        }
    }
    out.bbox_min[0] = min_x; out.bbox_min[1] = min_y; out.bbox_min[2] = min_z;
    out.bbox_max[0] = max_x; out.bbox_max[1] = max_y; out.bbox_max[2] = max_z;

    float dx = max_x - min_x, dy = max_y - min_y, dz = max_z - min_z;
    float diag = std::sqrt(dx * dx + dy * dy + dz * dz);
    if (diag < 1e-12f) diag = 1.0f;
    const float inv_cell = 250000.0f / diag;

    const size_t n_tris = raw_tris.size();
    std::vector<uint32_t> canon_tri_verts(n_tris * 3);
    std::vector<float> canon_pos;
    canon_pos.reserve(n_tris * 3);
    std::unordered_map<QuantKey, uint32_t, QuantKeyHash> weld_map;
    weld_map.reserve(n_tris);

    for (size_t t = 0; t < n_tris; ++t) {
        for (int k = 0; k < 3; ++k) {
            const float px = raw_tris[t].v[k][0];
            const float py = raw_tris[t].v[k][1];
            const float pz = raw_tris[t].v[k][2];
            QuantKey key{
                static_cast<int32_t>(std::lround((px - min_x) * inv_cell)),
                static_cast<int32_t>(std::lround((py - min_y) * inv_cell)),
                static_cast<int32_t>(std::lround((pz - min_z) * inv_cell))
            };
            auto it = weld_map.find(key);
            uint32_t cid;
            if (it == weld_map.end()) {
                cid = static_cast<uint32_t>(canon_pos.size() / 3);
                canon_pos.push_back(px);
                canon_pos.push_back(py);
                canon_pos.push_back(pz);
                weld_map.emplace(key, cid);
            } else {
                cid = it->second;
            }
            canon_tri_verts[t * 3 + k] = cid;
        }
    }

    const uint32_t n_canon = static_cast<uint32_t>(canon_pos.size() / 3);

    // Compute geometric face normals and filter degenerate triangles
    std::vector<float> face_normals(n_tris * 3, 0.0f);
    std::vector<uint8_t> valid_tri(n_tris, 0);
    for (size_t t = 0; t < n_tris; ++t) {
        uint32_t c0 = canon_tri_verts[t * 3];
        uint32_t c1 = canon_tri_verts[t * 3 + 1];
        uint32_t c2 = canon_tri_verts[t * 3 + 2];
        if (c0 == c1 || c1 == c2 || c2 == c0) continue;
        const float* p0 = &canon_pos[c0 * 3];
        const float* p1 = &canon_pos[c1 * 3];
        const float* p2 = &canon_pos[c2 * 3];
        float ax = p1[0] - p0[0], ay = p1[1] - p0[1], az = p1[2] - p0[2];
        float bx = p2[0] - p0[0], by = p2[1] - p0[1], bz = p2[2] - p0[2];
        float nx = ay * bz - az * by;
        float ny = az * bx - ax * bz;
        float nz = ax * by - ay * bx;
        float len = std::sqrt(nx * nx + ny * ny + nz * nz);
        if (len < 1e-20f) continue;
        face_normals[t * 3]     = nx / len;
        face_normals[t * 3 + 1] = ny / len;
        face_normals[t * 3 + 2] = nz / len;
        valid_tri[t] = 1;
    }

    // Build vertex -> incident triangle list in CSR layout for fast crease-angle normal splitting
    std::vector<uint32_t> counts(n_canon + 1, 0);
    for (size_t t = 0; t < n_tris; ++t) {
        if (!valid_tri[t]) continue;
        counts[canon_tri_verts[t * 3] + 1]++;
        counts[canon_tri_verts[t * 3 + 1] + 1]++;
        counts[canon_tri_verts[t * 3 + 2] + 1]++;
    }
    for (uint32_t i = 1; i <= n_canon; ++i) counts[i] += counts[i - 1];
    std::vector<uint32_t> csr_offsets = counts;
    std::vector<uint32_t> csr_tris(counts[n_canon]);
    for (size_t t = 0; t < n_tris; ++t) {
        if (!valid_tri[t]) continue;
        for (int k = 0; k < 3; ++k) {
            uint32_t c = canon_tri_verts[t * 3 + k];
            csr_tris[csr_offsets[c]++] = static_cast<uint32_t>(t);
        }
    }

    // Emit deduplicated (canonical_vertex, quantized_smooth_normal) pairs
    struct SplitVertKey {
        uint32_t cid;
        int16_t nx, ny, nz;
        bool operator==(const SplitVertKey& o) const {
            return cid == o.cid && nx == o.nx && ny == o.ny && nz == o.nz;
        }
    };
    struct SplitVertHash {
        size_t operator()(const SplitVertKey& k) const noexcept {
            uint64_t h = uint64_t(k.cid) * 2654435761ull;
            h ^= uint64_t(uint16_t(k.nx)) * 73856093ull;
            h ^= uint64_t(uint16_t(k.ny)) * 19349663ull;
            h ^= uint64_t(uint16_t(k.nz)) * 83492791ull;
            return static_cast<size_t>(h);
        }
    };
    std::unordered_map<SplitVertKey, uint32_t, SplitVertHash> split_map;
    split_map.reserve(n_canon * 2);

    out.positions.reserve(n_canon * 3);
    out.normals.reserve(n_canon * 3);
    out.indices.reserve(n_tris * 3);
    out.tri_colors.reserve(n_tris);

    // Track canonical->first output vertex for sharp edge endpoints
    std::vector<uint32_t> canon_out_rep(n_canon, 0);

    for (size_t t = 0; t < n_tris; ++t) {
        if (!valid_tri[t]) continue;
        const float* fn = &face_normals[t * 3];
        uint32_t out_v[3];
        for (int k = 0; k < 3; ++k) {
            uint32_t c = canon_tri_verts[t * 3 + k];
            float sx = 0.0f, sy = 0.0f, sz = 0.0f;
            uint32_t beg = counts[c], end = counts[c + 1];
            if (end - beg <= 64) {
                for (uint32_t idx = beg; idx < end; ++idx) {
                    uint32_t ot = csr_tris[idx];
                    const float* on = &face_normals[ot * 3];
                    float dot = fn[0] * on[0] + fn[1] * on[1] + fn[2] * on[2];
                    if (dot >= CREASE_COS) {
                        sx += on[0]; sy += on[1]; sz += on[2];
                    }
                }
            } else {
                sx = fn[0]; sy = fn[1]; sz = fn[2];
            }
            float sl = std::sqrt(sx * sx + sy * sy + sz * sz);
            if (sl < 1e-12f) { sx = fn[0]; sy = fn[1]; sz = fn[2]; }
            else { sx /= sl; sy /= sl; sz /= sl; }

            SplitVertKey sk{
                c,
                static_cast<int16_t>(std::lround(sx * 4096.0f)),
                static_cast<int16_t>(std::lround(sy * 4096.0f)),
                static_cast<int16_t>(std::lround(sz * 4096.0f))
            };
            uint32_t vid;
            auto sit = split_map.find(sk);
            if (sit == split_map.end()) {
                vid = static_cast<uint32_t>(out.positions.size() / 3);
                out.positions.push_back(canon_pos[c * 3]);
                out.positions.push_back(canon_pos[c * 3 + 1]);
                out.positions.push_back(canon_pos[c * 3 + 2]);
                out.normals.push_back(sx);
                out.normals.push_back(sy);
                out.normals.push_back(sz);
                split_map.emplace(sk, vid);
            } else {
                vid = sit->second;
            }
            canon_out_rep[c] = vid;
            out_v[k] = vid;
        }
        out.indices.push_back(out_v[0]);
        out.indices.push_back(out_v[1]);
        out.indices.push_back(out_v[2]);
        out.tri_colors.push_back(raw_tris[t].color);
    }

    // Extract sharp feature edges & open boundary edges
    struct EdgeState {
        int32_t first_tri; // >=0: seen once, -1: emitted sharp, -2: smooth internal
    };
    std::unordered_map<uint64_t, EdgeState> edge_map;
    edge_map.reserve(n_tris * 2);

    for (size_t t = 0; t < n_tris; ++t) {
        if (!valid_tri[t]) continue;
        uint32_t cv[3] = {
            canon_tri_verts[t * 3],
            canon_tri_verts[t * 3 + 1],
            canon_tri_verts[t * 3 + 2]
        };
        for (int e = 0; e < 3; ++e) {
            uint32_t a = cv[e], b = cv[(e + 1) % 3];
            uint32_t lo = std::min(a, b), hi = std::max(a, b);
            uint64_t key = (static_cast<uint64_t>(lo) << 32) | hi;
            auto it = edge_map.find(key);
            if (it == edge_map.end()) {
                edge_map.emplace(key, EdgeState{static_cast<int32_t>(t)});
            } else if (it->second.first_tri >= 0) {
                int32_t pt = it->second.first_tri;
                const float* n1 = &face_normals[pt * 3];
                const float* n2 = &face_normals[t * 3];
                float dot = n1[0] * n2[0] + n1[1] * n2[1] + n1[2] * n2[2];
                if (dot < CREASE_COS) {
                    out.edges.push_back(canon_out_rep[lo]);
                    out.edges.push_back(canon_out_rep[hi]);
                    it->second.first_tri = -1;
                } else {
                    it->second.first_tri = -2;
                }
            }
        }
    }
    for (const auto& kv : edge_map) {
        if (kv.second.first_tri >= 0) {
            uint32_t lo = static_cast<uint32_t>(kv.first >> 32);
            uint32_t hi = static_cast<uint32_t>(kv.first & 0xFFFFFFFFu);
            out.edges.push_back(canon_out_rep[lo]);
            out.edges.push_back(canon_out_rep[hi]);
        }
    }
}

bool load_stl_file(const std::string& path, MeshData& out, std::string& err) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        err = "Cannot open STL file.";
        return false;
    }

    struct stat st{};
    if (fstat(fileno(fp), &st) != 0 || st.st_size < 16) {
        std::fclose(fp);
        err = "STL file is empty or unreadable.";
        return false;
    }
    const uint64_t file_size = static_cast<uint64_t>(st.st_size);

    uint8_t header[84] = {0};
    size_t hdr_read = std::fread(header, 1, sizeof(header), fp);

    bool is_binary = false;
    uint32_t bin_tris = 0;
    if (hdr_read == 84) {
        std::memcpy(&bin_tris, header + 80, 4);
        uint64_t expected_size = 84ull + static_cast<uint64_t>(bin_tris) * 50ull;
        if (bin_tris > 0 && expected_size == file_size) {
            is_binary = true;
        } else {
            // Check first 512 bytes for NUL / binary bytes
            uint8_t probe[512];
            std::fseek(fp, 0, SEEK_SET);
            size_t pr = std::fread(probe, 1, sizeof(probe), fp);
            for (size_t i = 0; i < pr; ++i) {
                if (probe[i] == 0) {
                    is_binary = true;
                    break;
                }
            }
            if (is_binary && (file_size > 84)) {
                uint64_t max_possible = (file_size - 84ull) / 50ull;
                if (bin_tris == 0 || bin_tris > max_possible) {
                    bin_tris = static_cast<uint32_t>(max_possible);
                }
            }
        }
    }

    if (is_binary && bin_tris > 0) {
        // Detect Materialise Magics "COLOR=" vs VisCAM RGB555 convention
        bool magics_color = false;
        uint32_t base_color = DEFAULT_STL_COLOR;
        for (int i = 0; i <= 70; ++i) {
            if (std::memcmp(header + i, "COLOR=", 6) == 0) {
                magics_color = true;
                uint8_t r = header[i + 6], g = header[i + 7], b = header[i + 8];
                base_color = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
                break;
            }
        }

        std::fseek(fp, 84, SEEK_SET);
        std::vector<RawTri> raw_tris;
        raw_tris.resize(bin_tris);

        constexpr size_t CHUNK_TRIS = 8192;
        std::vector<uint8_t> buf(CHUNK_TRIS * 50);
        size_t idx = 0;
        while (idx < bin_tris) {
            size_t todo = std::min<size_t>(CHUNK_TRIS, bin_tris - idx);
            size_t got = std::fread(buf.data(), 50, todo, fp);
            if (got == 0) break;
            for (size_t i = 0; i < got; ++i) {
                const uint8_t* p = buf.data() + i * 50;
                RawTri& rt = raw_tris[idx + i];
                std::memcpy(rt.v[0], p + 12, 12);
                std::memcpy(rt.v[1], p + 24, 12);
                std::memcpy(rt.v[2], p + 36, 12);
                uint16_t attr = 0;
                std::memcpy(&attr, p + 48, 2);
                if (attr & 0x8000u) {
                    uint8_t r, g, b;
                    if (magics_color) {
                        // Materialise: bit 15 = 1 means per-facet override? Actually in Magics bit15=0 means custom!
                        r = static_cast<uint8_t>((attr & 0x1Fu) * 255u / 31u);
                        g = static_cast<uint8_t>(((attr >> 5) & 0x1Fu) * 255u / 31u);
                        b = static_cast<uint8_t>(((attr >> 10) & 0x1Fu) * 255u / 31u);
                    } else {
                        // VisCAM / SolidWorks: bit 15 = 1 valid, bits 10..14 R, 5..9 G, 0..4 B
                        r = static_cast<uint8_t>(((attr >> 10) & 0x1Fu) * 255u / 31u);
                        g = static_cast<uint8_t>(((attr >> 5) & 0x1Fu) * 255u / 31u);
                        b = static_cast<uint8_t>((attr & 0x1Fu) * 255u / 31u);
                    }
                    rt.color = 0xFF000000u | (uint32_t(r) << 16) | (uint32_t(g) << 8) | uint32_t(b);
                } else {
                    rt.color = base_color;
                }
            }
            idx += got;
        }
        std::fclose(fp);
        raw_tris.resize(idx);
        if (raw_tris.empty()) {
            err = "Binary STL contains 0 triangles.";
            return false;
        }
        build_mesh_from_raw_tris(raw_tris, ModelFormat::STL_BINARY, 1, out);
        return !out.empty();
    }

    // Parse ASCII STL
    std::fseek(fp, 0, SEEK_SET);
    std::string content;
    content.resize(static_cast<size_t>(file_size));
    size_t rd = std::fread(&content[0], 1, content.size(), fp);
    std::fclose(fp);
    content.resize(rd);

    std::vector<RawTri> raw_tris;
    raw_tris.reserve(rd / 180 + 16);
    uint32_t solid_count = 0;

    const char* p = content.c_str();
    const char* end = p + content.size();
    RawTri cur{};
    cur.color = DEFAULT_STL_COLOR;
    int v_in_tri = 0;

    while (p < end) {
        while (p < end && std::isspace(static_cast<unsigned char>(*p))) ++p;
        if (p >= end) break;

        if ((end - p >= 6) && (p[0] == 'v' || p[0] == 'V') &&
            strncasecmp(p, "vertex", 6) == 0 && std::isspace(static_cast<unsigned char>(p[6]))) {
            p += 6;
            char* next = nullptr;
            float vx = std::strtof(p, &next); if (next == p) { while (p < end && *p != '\n') ++p; continue; } p = next;
            float vy = std::strtof(p, &next); if (next == p) { while (p < end && *p != '\n') ++p; continue; } p = next;
            float vz = std::strtof(p, &next); if (next == p) { while (p < end && *p != '\n') ++p; continue; } p = next;
            if (v_in_tri < 3) {
                cur.v[v_in_tri][0] = vx;
                cur.v[v_in_tri][1] = vy;
                cur.v[v_in_tri][2] = vz;
                ++v_in_tri;
                if (v_in_tri == 3) {
                    raw_tris.push_back(cur);
                    v_in_tri = 0;
                }
            }
        } else if ((end - p >= 5) && (p[0] == 's' || p[0] == 'S') &&
                   strncasecmp(p, "solid", 5) == 0 &&
                   (end - p == 5 || std::isspace(static_cast<unsigned char>(p[5])))) {
            ++solid_count;
        }
        while (p < end && *p != '\n') ++p;
    }

    if (raw_tris.empty()) {
        err = "STL file contains no valid triangles.";
        return false;
    }
    build_mesh_from_raw_tris(raw_tris, ModelFormat::STL_ASCII, std::max<uint32_t>(1, solid_count), out);
    return !out.empty();
}

// ============================================================================
// Native C++ Fallback STEP Parser (for AP242 tessellated / FACETED_BREP / edges)
// ============================================================================

bool load_step_native_fallback(const std::string& path, MeshData& out, std::string& err) {
    FILE* fp = std::fopen(path.c_str(), "rb");
    if (!fp) {
        err = "Cannot open STEP file.";
        return false;
    }
    std::fseek(fp, 0, SEEK_END);
    long sz = std::ftell(fp);
    std::fseek(fp, 0, SEEK_SET);
    if (sz <= 0 || sz > 256 * 1024 * 1024L) {
        std::fclose(fp);
        err = "STEP file size out of range.";
        return false;
    }
    std::string text(static_cast<size_t>(sz), '\0');
    size_t rd = std::fread(&text[0], 1, text.size(), fp);
    std::fclose(fp);
    text.resize(rd);

    struct Vec3 { float x, y, z; };
    std::unordered_map<uint32_t, Vec3> cart_pts;
    std::unordered_map<uint32_t, uint32_t> vertex_to_pt;
    std::vector<std::vector<uint32_t>> poly_loops;
    std::vector<std::pair<uint32_t, uint32_t>> line_edges;

    // Scan statements '#id = ENTITY(...);'
    const char* s = text.c_str();
    const char* send = s + text.size();
    while (s < send) {
        const char* hash = static_cast<const char*>(std::memchr(s, '#', static_cast<size_t>(send - s)));
        if (!hash) break;
        // Must be statement start (preceded by newline, ';', or whitespace)
        if (hash > text.c_str()) {
            char prev = *(hash - 1);
            if (prev != '\n' && prev != '\r' && prev != ';' && prev != ' ' && prev != '\t') {
                s = hash + 1;
                continue;
            }
        }
        char* after_id = nullptr;
        unsigned long id = std::strtoul(hash + 1, &after_id, 10);
        if (after_id == hash + 1) { s = hash + 1; continue; }
        const char* p = after_id;
        while (p < send && std::isspace(static_cast<unsigned char>(*p))) ++p;
        if (p >= send || *p != '=') { s = after_id; continue; }
        ++p;
        while (p < send && std::isspace(static_cast<unsigned char>(*p))) ++p;

        const char* semi = static_cast<const char*>(std::memchr(p, ';', static_cast<size_t>(send - p)));
        if (!semi) break;

        if ( semi - p > 15 && std::memcmp(p, "CARTESIAN_POINT", 15) == 0) {
            // Find last '(' before ')'
            const char* lp = nullptr;
            for (const char* q = p + 15; q < semi; ++q) {
                if (*q == '(') lp = q;
            }
            if (lp) {
                char* nx = nullptr;
                float x = std::strtof(lp + 1, &nx);
                if (nx != lp + 1 && *nx == ',') {
                    char* ny = nullptr;
                    float y = std::strtof(nx + 1, &ny);
                    float z = 0.0f;
                    if (ny != nx + 1 && *ny == ',') {
                        z = std::strtof(ny + 1, nullptr);
                    }
                    cart_pts[static_cast<uint32_t>(id)] = Vec3{x, y, z};
                }
            }
        } else if (semi - p > 12 && std::memcmp(p, "VERTEX_POINT", 12) == 0) {
            const char* h2 = static_cast<const char*>(std::memchr(p + 12, '#', static_cast<size_t>(semi - (p + 12))));
            if (h2) {
                uint32_t pid = static_cast<uint32_t>(std::strtoul(h2 + 1, nullptr, 10));
                vertex_to_pt[static_cast<uint32_t>(id)] = pid;
            }
        } else if (semi - p > 9 && std::memcmp(p, "POLY_LOOP", 9) == 0) {
            std::vector<uint32_t> loop;
            const char* q = p + 9;
            while (q < semi) {
                const char* h2 = static_cast<const char*>(std::memchr(q, '#', static_cast<size_t>(semi - q)));
                if (!h2) break;
                char* e2 = nullptr;
                uint32_t pid = static_cast<uint32_t>(std::strtoul(h2 + 1, &e2, 10));
                if (e2 != h2 + 1) loop.push_back(pid);
                q = e2;
            }
            if (loop.size() >= 3) poly_loops.push_back(std::move(loop));
        } else if (semi - p > 10 && std::memcmp(p, "EDGE_CURVE", 10) == 0) {
            std::vector<uint32_t> refs;
            const char* q = p + 10;
            while (q < semi && refs.size() < 2) {
                const char* h2 = static_cast<const char*>(std::memchr(q, '#', static_cast<size_t>(semi - q)));
                if (!h2) break;
                char* e2 = nullptr;
                uint32_t rid = static_cast<uint32_t>(std::strtoul(h2 + 1, &e2, 10));
                if (e2 != h2 + 1) refs.push_back(rid);
                q = e2;
            }
            if (refs.size() >= 2) line_edges.emplace_back(refs[0], refs[1]);
        }
        s = semi + 1;
    }

    std::vector<RawTri> raw_tris;
    for (const auto& loop : poly_loops) {
        auto it0 = cart_pts.find(loop[0]);
        if (it0 == cart_pts.end()) continue;
        for (size_t i = 1; i + 1 < loop.size(); ++i) {
            auto it1 = cart_pts.find(loop[i]);
            auto it2 = cart_pts.find(loop[i + 1]);
            if (it1 == cart_pts.end() || it2 == cart_pts.end()) continue;
            RawTri rt{};
            rt.v[0][0] = it0->second.x; rt.v[0][1] = it0->second.y; rt.v[0][2] = it0->second.z;
            rt.v[1][0] = it1->second.x; rt.v[1][1] = it1->second.y; rt.v[1][2] = it1->second.z;
            rt.v[2][0] = it2->second.x; rt.v[2][1] = it2->second.y; rt.v[2][2] = it2->second.z;
            rt.color = DEFAULT_STEP_COLOR;
            raw_tris.push_back(rt);
        }
    }

    if (!raw_tris.empty()) {
        build_mesh_from_raw_tris(raw_tris, ModelFormat::STEP_NATIVE, 1, out);
        return true;
    }

    // Wireframe fallback from EDGE_CURVE endpoints
    if (!line_edges.empty()) {
        out = MeshData{};
        out.format = ModelFormat::STEP_NATIVE;
        out.part_count = 1;
        float min_x = 1e30f, min_y = 1e30f, min_z = 1e30f;
        float max_x = -1e30f, max_y = -1e30f, max_z = -1e30f;
        std::unordered_map<uint32_t, uint32_t> pt_to_idx;
        auto get_vid = [&](uint32_t vref) -> int32_t {
            auto vit = vertex_to_pt.find(vref);
            uint32_t pid = (vit != vertex_to_pt.end()) ? vit->second : vref;
            auto pit = cart_pts.find(pid);
            if (pit == cart_pts.end()) return -1;
            auto mit = pt_to_idx.find(pid);
            if (mit != pt_to_idx.end()) return static_cast<int32_t>(mit->second);
            uint32_t idx = static_cast<uint32_t>(out.positions.size() / 3);
            const Vec3& v = pit->second;
            out.positions.push_back(v.x);
            out.positions.push_back(v.y);
            out.positions.push_back(v.z);
            out.normals.push_back(0.0f);
            out.normals.push_back(0.0f);
            out.normals.push_back(1.0f);
            min_x = std::min(min_x, v.x); min_y = std::min(min_y, v.y); min_z = std::min(min_z, v.z);
            max_x = std::max(max_x, v.x); max_y = std::max(max_y, v.y); max_z = std::max(max_z, v.z);
            pt_to_idx[pid] = idx;
            return static_cast<int32_t>(idx);
        };
        for (const auto& ed : line_edges) {
            int32_t a = get_vid(ed.first);
            int32_t b = get_vid(ed.second);
            if (a >= 0 && b >= 0 && a != b) {
                out.edges.push_back(static_cast<uint32_t>(a));
                out.edges.push_back(static_cast<uint32_t>(b));
            }
        }
        if (!out.edges.empty()) {
            out.bbox_min[0] = min_x; out.bbox_min[1] = min_y; out.bbox_min[2] = min_z;
            out.bbox_max[0] = max_x; out.bbox_max[1] = max_y; out.bbox_max[2] = max_z;
            return true;
        }
    }

    err = "STEP B-Rep requires Node.js + bundled OCCT runtime.";
    return false;
}

// ============================================================================
// Persistent OpenCascade (occt-import-js) Worker Client + Disk Cache
// ============================================================================

struct StepWorker {
    std::mutex mtx;
    pid_t pid = -1;
    int to_child_fd = -1;
    int from_child_fd = -1;
    uint64_t next_id = 1;

    void stop_locked() {
        if (to_child_fd >= 0) { close(to_child_fd); to_child_fd = -1; }
        if (from_child_fd >= 0) { close(from_child_fd); from_child_fd = -1; }
        if (pid > 0) {
            kill(pid, SIGTERM);
            int status = 0;
            waitpid(pid, &status, 0);
            pid = -1;
        }
    }

    static std::string find_node_binary() {
        const char* candidates[] = {
            "/usr/bin/node",
            "/usr/local/bin/node",
            nullptr
        };
        for (int i = 0; candidates[i]; ++i) {
            if (access(candidates[i], X_OK) == 0) return candidates[i];
        }
        const char* path_env = std::getenv("PATH");
        if (path_env) {
            std::string pstr(path_env);
            size_t pos = 0;
            while (pos < pstr.size()) {
                size_t col = pstr.find(':', pos);
                std::string dir = (col == std::string::npos) ? pstr.substr(pos) : pstr.substr(pos, col - pos);
                if (!dir.empty()) {
                    std::string cand = dir + "/node";
                    if (access(cand.c_str(), X_OK) == 0) return cand;
                }
                if (col == std::string::npos) break;
                pos = col + 1;
            }
        }
        return "";
    }

    bool ensure_started_locked(const std::string& plugin_dir, std::string& err) {
        if (pid > 0) {
            int status = 0;
            pid_t r = waitpid(pid, &status, WNOHANG);
            if (r == 0) return true; // still alive
            pid = -1;
            stop_locked();
        }

        std::string worker_js = plugin_dir + "/step_worker.js";
        if (access(worker_js.c_str(), R_OK) != 0) {
            err = "Missing step_worker.js at " + worker_js;
            return false;
        }
        std::string node_bin = find_node_binary();
        if (node_bin.empty()) {
            err = "Node.js runtime not found.";
            return false;
        }

        int in_sv[2] = {-1, -1};
        int out_sv[2] = {-1, -1};
        if (socketpair(AF_UNIX, SOCK_STREAM, 0, in_sv) != 0 ||
            socketpair(AF_UNIX, SOCK_STREAM, 0, out_sv) != 0) {
            if (in_sv[0] >= 0) { close(in_sv[0]); close(in_sv[1]); }
            err = "Failed to create worker socketpair.";
            return false;
        }

        pid_t child = fork();
        if (child < 0) {
            close(in_sv[0]); close(in_sv[1]);
            close(out_sv[0]); close(out_sv[1]);
            err = "Failed to fork STEP worker.";
            return false;
        }
        if (child == 0) {
            // Child process: auto-terminate if Double Commander exits
            prctl(PR_SET_PDEATHSIG, SIGTERM);
            dup2(in_sv[0], STDIN_FILENO);
            dup2(out_sv[1], STDOUT_FILENO);
            int devnull = open("/dev/null", O_WRONLY);
            if (devnull >= 0) {
                dup2(devnull, STDERR_FILENO);
                close(devnull);
            }
            close(in_sv[0]); close(in_sv[1]);
            close(out_sv[0]); close(out_sv[1]);

            // Close any other inherited fds above STDERR
            for (int fd = 3; fd < 256; ++fd) close(fd);

            char* const argv[] = {
                const_cast<char*>(node_bin.c_str()),
                const_cast<char*>(worker_js.c_str()),
                nullptr
            };
            execv(node_bin.c_str(), argv);
            _exit(127);
        }

        close(in_sv[0]);
        close(out_sv[1]);
        fcntl(in_sv[1], F_SETFD, FD_CLOEXEC);
        fcntl(out_sv[0], F_SETFD, FD_CLOEXEC);

        pid = child;
        to_child_fd = in_sv[1];
        from_child_fd = out_sv[0];
        return true;
    }

    static std::string json_escape(const std::string& s) {
        std::string out;
        out.reserve(s.size() + 8);
        for (unsigned char c : s) {
            if (c == '\\') out += "\\\\";
            else if (c == '"') out += "\\\"";
            else if (c == '\n') out += "\\n";
            else if (c == '\r') out += "\\r";
            else if (c == '\t') out += "\\t";
            else out += static_cast<char>(c);
        }
        return out;
    }

    bool convert(const std::string& plugin_dir,
                 const std::string& input_path,
                 const std::string& cache_path,
                 std::string& err) {
        std::lock_guard<std::mutex> lk(mtx);
        if (!ensure_started_locked(plugin_dir, err)) return false;

        uint64_t req_id = next_id++;
        std::string req = "{\"id\":" + std::to_string(req_id) +
                          ",\"input\":\"" + json_escape(input_path) +
                          "\",\"output\":\"" + json_escape(cache_path) + "\"}\n";

        const char* wp = req.data();
        size_t rem = req.size();
        while (rem > 0) {
            ssize_t nw = send_no_sigpipe(to_child_fd, wp, rem);
            if (nw <= 0) {
                stop_locked();
                err = "Failed writing to STEP worker.";
                return false;
            }
            wp += nw;
            rem -= static_cast<size_t>(nw);
        }

        // Read single JSON response line (timeout 45s for huge CAD assemblies)
        std::string line;
        char ch = 0;
        while (true) {
            struct pollfd pfd{};
            pfd.fd = from_child_fd;
            pfd.events = POLLIN;
            int pr = poll(&pfd, 1, 45000);
            if (pr <= 0) {
                stop_locked();
                err = (pr == 0) ? "Timed out tessellating STEP file." : "Poll error reading STEP worker.";
                return false;
            }
            ssize_t nr = read(from_child_fd, &ch, 1);
            if (nr <= 0) {
                stop_locked();
                err = "STEP worker exited unexpectedly.";
                return false;
            }
            if (ch == '\n') break;
            if (line.size() < 65536) line.push_back(ch);
        }

        if (line.find("\"ok\":true") != std::string::npos) {
            return true;
        }
        auto epos = line.find("\"error\":\"");
        if (epos != std::string::npos) {
            epos += 9;
            auto eend = line.find('"', epos);
            err = (eend != std::string::npos) ? line.substr(epos, eend - epos) : line.substr(epos);
        } else {
            err = "Failed to parse STEP geometry.";
        }
        return false;
    }

    static ssize_t send_no_sigpipe(int fd, const char* buf, size_t len) {
        return send(fd, buf, len, MSG_NOSIGNAL);
    }
};

StepWorker g_step_worker;

std::string get_step_cache_path(const std::string& path, const struct stat& st) {
    const char* xdg = std::getenv("XDG_CACHE_HOME");
    const char* home = std::getenv("HOME");
    std::string base;
    if (xdg && *xdg) base = std::string(xdg) + "/wlx_step_stl";
    else if (home && *home) base = std::string(home) + "/.cache/wlx_step_stl";
    else base = "/tmp/wlx_step_stl_" + std::to_string(getuid());

    mkdir(base.c_str(), 0700);

    // FNV-1a 64-bit over path + size + mtime + format version
    uint64_t h = 14695981039346656037ull;
    auto mix_bytes = [&](const void* data, size_t n) {
        const uint8_t* b = static_cast<const uint8_t*>(data);
        for (size_t i = 0; i < n; ++i) {
            h ^= b[i];
            h *= 1099511628211ull;
        }
    };
    const uint32_t schema_ver = 2;
    mix_bytes(&schema_ver, sizeof(schema_ver));
    mix_bytes(path.data(), path.size());
    mix_bytes(&st.st_size, sizeof(st.st_size));
    mix_bytes(&st.st_mtim.tv_sec, sizeof(st.st_mtim.tv_sec));
    mix_bytes(&st.st_mtim.tv_nsec, sizeof(st.st_mtim.tv_nsec));

    char hex[32];
    std::snprintf(hex, sizeof(hex), "%016llx.mesh", static_cast<unsigned long long>(h));
    return base + "/" + hex;
}

bool load_step_file(const std::string& path,
                    const std::string& plugin_dir,
                    MeshData& out,
                    std::string& err) {
    struct stat st{};
    if (stat(path.c_str(), &st) != 0 || st.st_size <= 0) {
        err = "Cannot stat STEP file.";
        return false;
    }

    std::string cache_path = get_step_cache_path(path, st);
    if (access(cache_path.c_str(), R_OK) == 0) {
        std::string cache_err;
        if (read_wlx_mesh_file(cache_path, out, cache_err)) {
            return true;
        }
        unlink(cache_path.c_str());
    }

    std::string worker_err;
    if (g_step_worker.convert(plugin_dir, path, cache_path, worker_err)) {
        if (read_wlx_mesh_file(cache_path, out, err)) {
            return true;
        }
    }

    // Fallback to native C++ STEP reader if OCCT worker failed
    std::string fb_err;
    if (load_step_native_fallback(path, out, fb_err)) {
        return true;
    }

    err = !worker_err.empty() ? worker_err : fb_err;
    return false;
}

} // namespace

bool load_cad_file(const std::string& path,
                   const std::string& plugin_dir,
                   MeshData& out_mesh,
                   std::string& out_error) {
    std::string ext = to_lower_ext(path);
    if (ext == "stl") {
        return load_stl_file(path, out_mesh, out_error);
    }
    if (ext == "step" || ext == "stp" || ext == "p21" ||
        ext == "igs" || ext == "iges" || ext == "brep" || ext == "brp") {
        return load_step_file(path, plugin_dir, out_mesh, out_error);
    }
    out_error = "Unsupported file extension: ." + ext;
    return false;
}

void shutdown_step_worker() {
    std::lock_guard<std::mutex> lk(g_step_worker.mtx);
    g_step_worker.stop_locked();
}
