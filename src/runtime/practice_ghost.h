#pragma once
#include <cstdint>

namespace practice_ghost {

// Captures the active PlayerCam view matrix (16 row-major floats from out+0xC0..0xFC)
// and perspective frustum parameters on the PPU thread.
void set_camera(const float* view16, float half_fov, float near_z, float far_z, uint64_t frame);

// Renders remote Free Practice ghost cars over the presented frame on the RSX WebGL2 thread.
// Returns true if any GL state was modified; false (zero GL calls) when idle or camera is stale.
bool draw_gl(int ww, int wh);

// Static host-memory staging buffers used by the browser JS bridge (window.fcePractice).
float* local_pose_buffer();
float* ghost_input_buffer();

}  // namespace practice_ghost

extern "C" {
// Returns 1 if the local player car is active on-track (writing [x, y, z, yaw, speed, lap, pitch, roll] to out8),
// or 0 in menus / invalid state.
int f1ce_practice_local_pose8(float* out8);

// Updates the active list of remote ghost cars (up to 16, each 6 floats: [x, y, z, yaw, speed, color_idx]).
void f1ce_practice_set_ghosts(int count, const float* data);
}
