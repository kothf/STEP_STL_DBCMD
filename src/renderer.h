#ifndef WLX_STEP_STL_RENDERER_H
#define WLX_STEP_STL_RENDERER_H

#include "mesh.h"
#include <cstdint>
#include <vector>

enum class RenderMode : int {
    SHADED_EDGES = 0,
    SHADED       = 1,
    XRAY         = 2,
    WIREFRAME    = 3,
};

struct CameraState {
    float yaw   = -0.78539816f; // -45 deg (Front-Right-Top isometric)
    float pitch =  0.61547971f; // ~35.264 deg true isometric
    float zoom  =  1.0f;        // >1 zoomed in, <1 zoomed out
    float pan_x =  0.0f;        // view-space pan right (world units)
    float pan_y =  0.0f;        // view-space pan up (world units)
    bool  ortho =  false;       // false = perspective, true = orthographic
    bool  z_up  =  true;        // true = Z-up (CAD), false = Y-up
    RenderMode mode = RenderMode::SHADED_EDGES;
    bool  dark_theme = true;
    bool  show_hud   = true;

    void reset_fit() {
        yaw   = -0.78539816f;
        pitch =  0.61547971f;
        zoom  =  1.0f;
        pan_x =  0.0f;
        pan_y =  0.0f;
    }
};

struct CameraBasis {
    float right[3];
    float up[3];
    float eye_dir[3]; // unit vector from target toward camera eye
};

CameraBasis compute_camera_basis(const CameraState& cam);

class SoftwareRenderer {
public:
    // Render into Cairo ARGB32 buffer (BGRA little-endian byte order, stride bytes per row).
    // ssaa = 1 during interactive drag/scroll, ssaa = 2 when settled for crisp anti-aliasing.
    void render(const MeshData& mesh,
                const CameraState& cam,
                int out_width,
                int out_height,
                uint8_t* out_argb32,
                int out_stride,
                int ssaa = 1);

private:
    std::vector<uint32_t> fb_color_;
    std::vector<float>    fb_depth_;
};

#endif /* WLX_STEP_STL_RENDERER_H */
