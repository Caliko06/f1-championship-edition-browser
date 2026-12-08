// Free Practice Ghost Cars: local car pose reader, remote ghost buffer, and WebGL2 solid 2006 F1 car renderer.
#include "practice_ghost.h"

#include <algorithm>
#include <atomic>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>

#include "kernel.h"
#include "rsx.h"

#ifdef __EMSCRIPTEN__
#include <GLES3/gl3.h>
#include <emscripten/emscripten.h>
#define PG_KEEPALIVE EMSCRIPTEN_KEEPALIVE
#else
#define PG_KEEPALIVE
#endif

namespace {

constexpr int kMaxGhosts = 16;
constexpr u32 kTrackLogicPtr = 0x100DB3B8;
constexpr u32 kPlayerMgrPtr = 0x100DE2A0;

struct CameraSnap {
    float view[16] = {};
    float half_fov = 0.0f;
    float near_z = 0.1f;
    float far_z = 2000.0f;
    uint64_t frame = 0;
    bool valid = false;
};

struct GhostPose {
    float x = 0, y = 0, z = 0, yaw = 0, speed = 0, color_idx = 0;
    float pitch = 0, roll = 0, wheel_angle = 0;
};

// Remote poses as they arrive (index.html fcePractice.pushSnapshot), played out on the render thread a little in the
// past so there is almost always a snapshot on both sides of the drawn instant: per ghost a 16-entry ring on the
// sender's clock, a clock offset (lowest transit wins, slow rise for drift) and an RFC 3550 jitter estimate.
struct Snap {
    double t;                    // sender clock, ms
    float x, y, z, yaw, pitch, roll, speed;
};
struct SnapGhost {
    int id = 0;
    Snap ring[16];
    int head = 0, count = 0;     // ring[(head - 1) & 15] is the newest
    double offset = 0;           // local ms - sender ms (lowest-transit estimate)
    double jitter = 0;           // RFC 3550: J += (|D| - J) / 16, ms
    double interval = 50;        // EWMA of the sender's send interval, ms
    double last_recv = 0, last_sender = 0;
    double lat = 0;              // smoothed offset + playout delay, ms (render thread)
    double delay = 100;          // lat - offset: the playout delay actually in use (log)
    // render thread: last drawn state, a decaying correction that hides a snap back from extrapolation
    double drawn_t = 0;
    float raw[3] = {}, drawn[3] = {}, drawn_v[3] = {}, corr[3] = {};
    float wheel_angle = 0.0f;
    bool drawn_valid = false;
};

std::mutex g_cam_mtx;
CameraSnap g_cam;

std::mutex g_ghost_mtx;
std::atomic<int> g_ghost_count{0};
std::atomic<int> g_practice_active{0};
GhostPose g_ghosts[kMaxGhosts];
SnapGhost g_snap[kMaxGhosts];
std::atomic<int> g_snap_count{0};

alignas(16) float g_local_pose_buf[8] = {};
alignas(16) float g_ghost_input_buf[kMaxGhosts * 6] = {};

bool valid_ram(u32 ea, u32 size) {
    return ea != 0 && (ea & 3u) == 0 && ea < mem::RSX_LOCAL && mem::readable(ea, size);
}

#ifdef __EMSCRIPTEN__
// ============================================================================
// Solid 2006 Formula 1 Car Procedural Mesh & PBR-Lite WebGL2 Renderer
// Car-local frame: +X right, +Y up, +Z forward, y = 0 asphalt plane (metres).
// Every triangle (p0, p1, p2) has cross(p1 - p0, p2 - p0) pointing OUTWARD.
// Material IDs in a_mat.x:
//   0 = Primary livery clearcoat paint (optional nose/flank stripe via u,v)
//   1 = Secondary livery clearcoat paint
//   2 = Accent livery trim (stripes, T-cam pod)
//   3 = Exposed woven carbon fiber (floor, diffuser, suspension, pylons, cockpit)
//   4 = 2006 FIA 4-groove tire rubber (tread grooves + spinning sidewall arcs)
//   5 = Recessed 13" metallic alloy rim (rotating 7-spoke + center locknut)
//   6 = Driver helmet shell (smooth UV-sphere + team racing stripe)
//   7 = Dark curved mirror visor / mirror glass
//   8 = Glowing ruby FIA rear rain light
//   9 = Deep recessed dark intake / cockpit cavity
// ============================================================================
constexpr float kPi = 3.14159265358979f;
constexpr float kTwoPi = 6.28318530718f;

struct V3 { float x, y, z; };

V3 operator+(V3 a, V3 b) { return {a.x + b.x, a.y + b.y, a.z + b.z}; }
V3 operator-(V3 a, V3 b) { return {a.x - b.x, a.y - b.y, a.z - b.z}; }
V3 operator*(V3 a, float s) { return {a.x * s, a.y * s, a.z * s}; }
float dot(V3 a, V3 b) { return a.x * b.x + a.y * b.y + a.z * b.z; }
V3 cross(V3 a, V3 b) { return {a.y * b.z - a.z * b.y, a.z * b.x - a.x * b.z, a.x * b.y - a.y * b.x}; }
V3 norm(V3 v) {
    const float len = std::sqrt(v.x * v.x + v.y * v.y + v.z * v.z);
    return len > 1e-6f ? V3{v.x / len, v.y / len, v.z / len} : V3{0.0f, 1.0f, 0.0f};
}

struct Vertex {
    float px, py, pz;
    float nx, ny, nz;
    float mat, ao, u, v;
};

void push_tri_v(std::vector<Vertex>& out, Vertex a, Vertex b, Vertex c) {
    // Verify outward winding against averaged vertex normal; swap b/c if inverted.
    const V3 p0{a.px, a.py, a.pz}, p1{b.px, b.py, b.pz}, p2{c.px, c.py, c.pz};
    const V3 g = cross(p1 - p0, p2 - p0);
    const V3 n{a.nx + b.nx + c.nx, a.ny + b.ny + c.ny, a.nz + b.nz + c.nz};
    if (dot(g, n) < 0.0f) std::swap(b, c);
    out.push_back(a);
    out.push_back(b);
    out.push_back(c);
}

void push_flat_tri(std::vector<Vertex>& out, V3 p0, V3 p1, V3 p2,
                   float mat, float ao, float u0 = 0, float v0 = 0,
                   float u1 = 1, float v1 = 0, float u2 = 1, float v2 = 1) {
    const V3 n = norm(cross(p1 - p0, p2 - p0));
    out.push_back({p0.x, p0.y, p0.z, n.x, n.y, n.z, mat, ao, u0, v0});
    out.push_back({p1.x, p1.y, p1.z, n.x, n.y, n.z, mat, ao, u1, v1});
    out.push_back({p2.x, p2.y, p2.z, n.x, n.y, n.z, mat, ao, u2, v2});
}

void push_flat_quad(std::vector<Vertex>& out, V3 p0, V3 p1, V3 p2, V3 p3,
                    float mat, float ao, float u0 = 0, float v0 = 0, float u1 = 1, float v1 = 1) {
    const V3 n = norm(cross(p1 - p0, p2 - p0));
    out.push_back({p0.x, p0.y, p0.z, n.x, n.y, n.z, mat, ao, u0, v0});
    out.push_back({p1.x, p1.y, p1.z, n.x, n.y, n.z, mat, ao, u1, v0});
    out.push_back({p2.x, p2.y, p2.z, n.x, n.y, n.z, mat, ao, u1, v1});
    out.push_back({p0.x, p0.y, p0.z, n.x, n.y, n.z, mat, ao, u0, v0});
    out.push_back({p2.x, p2.y, p2.z, n.x, n.y, n.z, mat, ao, u1, v1});
    out.push_back({p3.x, p3.y, p3.z, n.x, n.y, n.z, mat, ao, u0, v1});
}

// Mirrors triangles [start_idx, out.size()) across X = 0 while preserving strict outward winding.
void mirror_x_tris(std::vector<Vertex>& out, size_t start_idx) {
    const size_t end_idx = out.size();
    out.reserve(end_idx + (end_idx - start_idx));
    for (size_t i = start_idx; i + 2 < end_idx; i += 3) {
        Vertex a = out[i];
        Vertex b = out[i + 2];
        Vertex c = out[i + 1];
        a.px = -a.px; a.nx = -a.nx;
        b.px = -b.px; b.nx = -b.nx;
        c.px = -c.px; c.nx = -c.nx;
        out.push_back(a);
        out.push_back(b);
        out.push_back(c);
    }
}

// General 8-corner hexahedron: b00(-x,lo), b10(+x,lo), b11(+x,hi), b01(-x,hi) at back (z0),
// f00..f01 at front (z1 > z0). All 6 faces strictly outward-wound.
void add_hex(std::vector<Vertex>& out,
             V3 b00, V3 b10, V3 b11, V3 b01,
             V3 f00, V3 f10, V3 f11, V3 f01,
             float mat, float ao_top = 1.0f, float ao_side = 0.86f, float ao_bot = 0.42f,
             float mat_front = -1.0f, float mat_top = -1.0f) {
    const float mf = mat_front >= 0.0f ? mat_front : mat;
    const float mt = mat_top >= 0.0f ? mat_top : mat;
    // Negative U range [-2, -1] disables Mat 0 loft stripes on boxed panels; [0, 1] gives 2D UVs to carbon & rain light.
    const float u0 = (mat == 0.0f) ? -2.0f : 0.0f;
    const float u1 = (mat == 0.0f) ? -1.0f : 1.0f;
    const float uf0 = (mf == 0.0f) ? -2.0f : 0.0f;
    const float uf1 = (mf == 0.0f) ? -1.0f : 1.0f;
    const float ut0 = (mt == 0.0f) ? -2.0f : 0.0f;
    const float ut1 = (mt == 0.0f) ? -1.0f : 1.0f;
    push_flat_quad(out, f00, f10, f11, f01, mf,  ao_side, uf0, 0.0f, uf1, 1.0f);   // front (+Z)
    push_flat_quad(out, b10, b00, b01, b11, mat, ao_side, u0,  0.0f, u1,  1.0f);   // back (-Z)
    push_flat_quad(out, b00, f00, f01, b01, mat, ao_side, u0,  0.0f, u1,  1.0f);   // left (-X)
    push_flat_quad(out, f10, b10, b11, f11, mat, ao_side, u0,  0.0f, u1,  1.0f);   // right (+X)
    push_flat_quad(out, f01, f11, b11, b01, mt,  ao_top,  ut0, 0.0f, ut1, 1.0f);   // top (+Y)
    push_flat_quad(out, b00, b10, f10, f00, mat, ao_bot,  u0,  0.0f, u1,  1.0f);   // bottom (-Y)
}

void add_taper_box(std::vector<Vertex>& out, float z0, float z1,
                   float x0, float x1, float y0_lo, float y0_hi, float y1_lo, float y1_hi,
                   float mat, float ao_top = 1.0f, float ao_side = 0.85f, float ao_bot = 0.40f) {
    add_hex(out,
            {-x0, y0_lo, z0}, {x0, y0_lo, z0}, {x0, y0_hi, z0}, {-x0, y0_hi, z0},
            {-x1, y1_lo, z1}, {x1, y1_lo, z1}, {x1, y1_hi, z1}, {-x1, y1_hi, z1},
            mat, ao_top, ao_side, ao_bot);
}

void add_offset_box(std::vector<Vertex>& out, float cx0, float cx1, float z0, float z1,
                    float y0_lo, float y0_hi, float y1_lo, float y1_hi,
                    float w0, float w1, float mat,
                    float ao_top = 1.0f, float ao_side = 0.85f, float ao_bot = 0.42f,
                    float mat_front = -1.0f) {
    add_hex(out,
            {cx0 - w0, y0_lo, z0}, {cx0 + w0, y0_lo, z0}, {cx0 + w0, y0_hi, z0}, {cx0 - w0, y0_hi, z0},
            {cx1 - w1, y1_lo, z1}, {cx1 + w1, y1_lo, z1}, {cx1 + w1, y1_hi, z1}, {cx1 - w1, y1_hi, z1},
            mat, ao_top, ao_side, ao_bot, mat_front);
}

// Slim aerodynamic elliptical carbon strut (wishbones, pushrods, mirror stalks) from A to B.
void add_strut(std::vector<Vertex>& out, V3 a, V3 b, float rx, float ry, float mat, float ao = 0.72f, int segs = 6) {
    const V3 d = norm(b - a);
    const V3 up = std::fabs(d.y) < 0.9f ? V3{0.0f, 1.0f, 0.0f} : V3{1.0f, 0.0f, 0.0f};
    const V3 u_ax = norm(cross(up, d));
    const V3 v_ax = cross(d, u_ax);   // right-handed: cross(u_ax, v_ax) = d

    V3 r0[12], r1[12], nr[12];
    const int n = std::min(segs, 12);
    for (int i = 0; i < n; i++) {
        const float ang = (float)i * kTwoPi / (float)n;
        const float ca = std::cos(ang), sa = std::sin(ang);
        const V3 off = u_ax * (rx * ca) + v_ax * (ry * sa);
        r0[i] = a + off;
        r1[i] = b + off;
        nr[i] = norm(u_ax * (ca / rx) + v_ax * (sa / ry));
    }
    for (int i = 0; i < n; i++) {
        const int j = (i + 1) % n;
        const float u0 = (float)i / (float)n, u1 = (float)(i + 1) / (float)n;
        Vertex va{r0[i].x, r0[i].y, r0[i].z, nr[i].x, nr[i].y, nr[i].z, mat, ao, u0, 0.0f};
        Vertex vb{r0[j].x, r0[j].y, r0[j].z, nr[j].x, nr[j].y, nr[j].z, mat, ao, u1, 0.0f};
        Vertex vc{r1[j].x, r1[j].y, r1[j].z, nr[j].x, nr[j].y, nr[j].z, mat, ao, u1, 1.0f};
        Vertex vd{r1[i].x, r1[i].y, r1[i].z, nr[i].x, nr[i].y, nr[i].z, mat, ao, u0, 1.0f};
        push_tri_v(out, va, vb, vc);
        push_tri_v(out, va, vc, vd);
    }
    for (int i = 0; i < n; i++) {
        const int j = (i + 1) % n;
        push_flat_tri(out, a, r0[j], r0[i], mat, ao * 0.85f);
        push_flat_tri(out, b, r1[i], r1[j], mat, ao * 0.85f);
    }
}

// Smooth closed-ring loft along increasing Z.
// Each ring[s][k] runs clockwise around +Z (top -> +X -> bottom -> -X), so cross(T_z, T_k) points OUTWARD.
struct LoftRing {
    std::vector<V3> pts;
    std::vector<float> ao;
    float u_coord = 0.0f;
};

void add_loft(std::vector<Vertex>& out, const std::vector<LoftRing>& rings,
              float mat, bool cap_back, bool cap_front,
              float mat_back = -1.0f, float mat_front = -1.0f,
              int cockpit_start_s = -1, int cockpit_end_s = -1) {
    const int S = (int)rings.size();
    if (S < 2) return;
    const int M = (int)rings[0].pts.size();
    if (M < 3) return;

    // Smooth vertex normals by accumulating area-weighted quad normals.
    std::vector<std::vector<V3>> nrm(S, std::vector<V3>(M, {0.0f, 0.0f, 0.0f}));
    for (int s = 0; s + 1 < S; s++) {
        for (int k = 0; k < M; k++) {
            const int k1 = (k + 1) % M;
            const V3& p00 = rings[s].pts[k];
            const V3& p10 = rings[s + 1].pts[k];
            const V3& p11 = rings[s + 1].pts[k1];
            const V3& p01 = rings[s].pts[k1];
            const V3 fn = cross(p10 - p00, p11 - p00) + cross(p11 - p00, p01 - p00);
            nrm[s][k] = nrm[s][k] + fn;
            nrm[s + 1][k] = nrm[s + 1][k] + fn;
            nrm[s + 1][k1] = nrm[s + 1][k1] + fn;
            nrm[s][k1] = nrm[s][k1] + fn;
        }
    }
    for (int s = 0; s < S; s++) {
        for (int k = 0; k < M; k++) nrm[s][k] = norm(nrm[s][k]);
    }

    for (int s = 0; s + 1 < S; s++) {
        const float u0 = rings[s].u_coord;
        const float u1 = rings[s + 1].u_coord;
        for (int k = 0; k < M; k++) {
            const int k1 = (k + 1) % M;
            const float v0 = (float)k / (float)M;
            const float v1 = (float)(k + 1) / (float)M;
            float qmat = mat;
            // Inside the open cockpit recess (top-center faces k==0 and k==M-1), use dark cavity Mat 9.
            if (cockpit_start_s >= 0 && s >= cockpit_start_s && s < cockpit_end_s && (k == 0 || k == M - 1)) {
                qmat = 9.0f;
            }
            const V3& p00 = rings[s].pts[k];
            const V3& p10 = rings[s + 1].pts[k];
            const V3& p11 = rings[s + 1].pts[k1];
            const V3& p01 = rings[s].pts[k1];
            const V3& n00 = nrm[s][k];
            const V3& n10 = nrm[s + 1][k];
            const V3& n11 = nrm[s + 1][k1];
            const V3& n01 = nrm[s][k1];
            const float a00 = rings[s].ao[k];
            const float a10 = rings[s + 1].ao[k];
            const float a11 = rings[s + 1].ao[k1];
            const float a01 = rings[s].ao[k1];

            Vertex va{p00.x, p00.y, p00.z, n00.x, n00.y, n00.z, qmat, a00, u0, v0};
            Vertex vb{p10.x, p10.y, p10.z, n10.x, n10.y, n10.z, qmat, a10, u1, v0};
            Vertex vc{p11.x, p11.y, p11.z, n11.x, n11.y, n11.z, qmat, a11, u1, v1};
            Vertex vd{p01.x, p01.y, p01.z, n01.x, n01.y, n01.z, qmat, a01, u0, v1};
            push_tri_v(out, va, vb, vc);
            push_tri_v(out, va, vc, vd);
        }
    }

    if (cap_back) {
        V3 c{0, 0, 0};
        for (const V3& p : rings[0].pts) c = c + p;
        c = c * (1.0f / (float)M);
        const float mb = mat_back >= 0.0f ? mat_back : mat;
        for (int k = 0; k < M; k++) {
            const int k1 = (k + 1) % M;
            push_flat_tri(out, c, rings[0].pts[k], rings[0].pts[k1], mb, 0.72f, -1.0f, 0.0f, -1.0f, 0.0f, -1.0f, 0.0f);
        }
    }
    if (cap_front) {
        V3 c{0, 0, 0};
        for (const V3& p : rings[S - 1].pts) c = c + p;
        c = c * (1.0f / (float)M);
        const float mf = mat_front >= 0.0f ? mat_front : mat;
        for (int k = 0; k < M; k++) {
            const int k1 = (k + 1) % M;
            push_flat_tri(out, c, rings[S - 1].pts[k1], rings[S - 1].pts[k], mf, 0.85f, -1.0f, 0.0f, -1.0f, 0.0f, -1.0f, 0.0f);
        }
    }
}

// 1. Underfloor, tea-tray splitter, stepped rear diffuser with 4 vertical strakes, rear crash structure, FIA rain light.
void add_floor_and_diffuser(std::vector<Vertex>& v) {
    // Tea-tray front splitter (z = +0.10 .. +0.52)
    add_taper_box(v, 0.10f, 0.52f, 0.36f, 0.22f, 0.036f, 0.062f, 0.036f, 0.056f, 3.0f, 0.65f, 0.55f, 0.25f);
    // Main flat carbon floor under sidepods (z = -1.05 .. +0.34, width +-0.68m)
    add_taper_box(v, -1.05f, 0.34f, 0.68f, 0.66f, 0.036f, 0.066f, 0.036f, 0.066f, 3.0f, 0.62f, 0.58f, 0.25f);
    // Rear floor narrowing cleanly ahead of rear tires (z = -1.52 .. -1.05)
    add_taper_box(v, -1.52f, -1.05f, 0.48f, 0.64f, 0.036f, 0.066f, 0.036f, 0.066f, 3.0f, 0.60f, 0.55f, 0.25f);

    // Stepped rear diffuser ramp (z = -2.14 .. -1.52, rising upward from y=0.04 to y=0.19)
    add_taper_box(v, -2.14f, -1.52f, 0.47f, 0.48f, 0.155f, 0.205f, 0.036f, 0.072f, 3.0f, 0.58f, 0.52f, 0.28f);
    // Diffuser outer end-fences (left & right at x = +-0.47m)
    const size_t fence_start = v.size();
    add_offset_box(v, 0.47f, 0.47f, -2.14f, -1.52f, 0.042f, 0.215f, 0.040f, 0.145f, 0.012f, 0.012f, 3.0f, 0.72f, 0.62f, 0.35f);
    // 4 vertical diffuser strakes (x = +-0.14m and +-0.32m)
    add_offset_box(v, 0.14f, 0.14f, -2.14f, -1.56f, 0.044f, 0.180f, 0.040f, 0.090f, 0.008f, 0.008f, 3.0f, 0.65f, 0.50f, 0.30f);
    add_offset_box(v, 0.32f, 0.32f, -2.14f, -1.56f, 0.044f, 0.185f, 0.040f, 0.095f, 0.008f, 0.008f, 3.0f, 0.65f, 0.50f, 0.30f);
    mirror_x_tris(v, fence_start);

    // Rear crash structure (z = -2.24 .. -1.62)
    add_taper_box(v, -2.24f, -1.62f, 0.082f, 0.125f, 0.145f, 0.270f, 0.110f, 0.300f, 3.0f, 0.75f, 0.68f, 0.38f);

    // Glowing ruby FIA rear rain light (Mat 8) on the rear crash structure tip
    add_hex(v,
            {-0.036f, 0.165f, -2.275f}, {0.036f, 0.165f, -2.275f}, {0.036f, 0.245f, -2.275f}, {-0.036f, 0.245f, -2.275f},
            {-0.040f, 0.162f, -2.235f}, {0.040f, 0.162f, -2.235f}, {0.040f, 0.248f, -2.235f}, {-0.040f, 0.248f, -2.235f},
            8.0f, 1.0f, 1.0f, 0.9f);
}

// 2. Smoothly lofted 2006 needle nosecone & monocoque (z = -0.35 .. +2.34) + cockpit collar + steering wheel + mirrors.
void add_nose_monocoque_cockpit(std::vector<Vertex>& v) {
    struct MonoStation {
        float z;
        float y_top_c, y_sh, y_hi, y_mid, y_lo, y_bot;
        float x_sh, x_hi, x_mid, x_lo, x_bot;
        float u;
    };
    // 12 sculpted stations from rear of cockpit (z = -0.35) to slender 2006 needle nose tip (z = +2.34).
    // Stations 1..4 dip y_top_c down to y=0.41..0.44m to form the real concave cockpit opening.
    static constexpr MonoStation kSt[] = {
        // z       y_top  y_sh   y_hi   y_mid  y_lo   y_bot  x_sh   x_hi   x_mid  x_lo   x_bot  u
        {-0.35f,  0.56f, 0.62f, 0.56f, 0.34f, 0.14f, 0.06f, 0.16f, 0.27f, 0.28f, 0.26f, 0.21f, 0.00f},
        {-0.26f,  0.41f, 0.61f, 0.57f, 0.34f, 0.14f, 0.06f, 0.18f, 0.28f, 0.29f, 0.26f, 0.21f, 0.05f},
        {-0.02f,  0.40f, 0.58f, 0.56f, 0.34f, 0.14f, 0.06f, 0.19f, 0.28f, 0.29f, 0.26f, 0.21f, 0.14f},
        { 0.24f,  0.42f, 0.56f, 0.55f, 0.34f, 0.15f, 0.07f, 0.18f, 0.27f, 0.28f, 0.25f, 0.20f, 0.23f},
        { 0.42f,  0.57f, 0.56f, 0.53f, 0.34f, 0.16f, 0.08f, 0.16f, 0.26f, 0.27f, 0.24f, 0.19f, 0.30f},
        { 0.72f,  0.56f, 0.54f, 0.50f, 0.34f, 0.18f, 0.12f, 0.15f, 0.24f, 0.25f, 0.22f, 0.16f, 0.42f},
        { 1.06f,  0.51f, 0.49f, 0.45f, 0.33f, 0.21f, 0.16f, 0.13f, 0.21f, 0.22f, 0.19f, 0.13f, 0.55f},
        { 1.40f,  0.45f, 0.43f, 0.39f, 0.30f, 0.22f, 0.18f, 0.11f, 0.17f, 0.18f, 0.15f, 0.10f, 0.68f},
        { 1.72f,  0.38f, 0.36f, 0.33f, 0.26f, 0.21f, 0.18f, 0.09f, 0.13f, 0.14f, 0.11f, 0.07f, 0.80f},
        { 2.02f,  0.30f, 0.29f, 0.26f, 0.22f, 0.19f, 0.17f, 0.07f, 0.10f, 0.10f, 0.08f, 0.05f, 0.90f},
        { 2.24f,  0.24f, 0.23f, 0.21f, 0.19f, 0.17f, 0.16f, 0.045f, 0.068f, 0.070f, 0.055f, 0.036f, 0.97f},
        { 2.34f,  0.205f, 0.20f, 0.19f, 0.178f, 0.168f, 0.162f, 0.028f, 0.042f, 0.044f, 0.034f, 0.022f, 1.00f},
    };
    std::vector<LoftRing> rings;
    rings.reserve(sizeof(kSt) / sizeof(kSt[0]));
    for (const auto& s : kSt) {
        LoftRing r;
        r.u_coord = s.u;
        r.pts = {
            { 0.0f,   s.y_top_c, s.z},   // 0 top center
            { s.x_sh, s.y_sh,    s.z},   // 1 right inner shoulder
            { s.x_hi, s.y_hi,    s.z},   // 2 right upper corner
            { s.x_mid,s.y_mid,   s.z},   // 3 right mid flank
            { s.x_lo, s.y_lo,    s.z},   // 4 right lower flank
            { s.x_bot,s.y_bot,   s.z},   // 5 right bottom
            { 0.0f,   s.y_bot,   s.z},   // 6 bottom center
            {-s.x_bot,s.y_bot,   s.z},   // 7 left bottom
            {-s.x_lo, s.y_lo,    s.z},   // 8 left lower flank
            {-s.x_mid,s.y_mid,   s.z},   // 9 left mid flank
            {-s.x_hi, s.y_hi,    s.z},   // 10 left upper corner
            {-s.x_sh, s.y_sh,    s.z},   // 11 left inner shoulder
        };
        r.ao = {0.98f, 1.00f, 0.96f, 0.86f, 0.68f, 0.45f, 0.36f, 0.45f, 0.68f, 0.86f, 0.96f, 1.00f};
        rings.push_back(std::move(r));
    }
    add_loft(v, rings, 0.0f, true, true, 3.0f, 1.0f, 1, 4);

    // Sculpted cockpit surround collar (left/right HANS bolsters + rear headrest bolster + front windscreen lip)
    const size_t collar_start = v.size();
    add_offset_box(v, 0.215f, 0.210f, -0.34f, 0.24f, 0.54f, 0.655f, 0.53f, 0.595f, 0.042f, 0.036f, 0.0f, 1.0f, 0.92f, 0.65f);
    // Accent trim lip along top of cockpit surround
    add_offset_box(v, 0.205f, 0.200f, -0.32f, 0.22f, 0.648f, 0.665f, 0.588f, 0.604f, 0.022f, 0.018f, 2.0f, 1.0f, 0.95f, 0.70f);
    mirror_x_tris(v, collar_start);
    // Rear headrest bolster behind helmet
    add_taper_box(v, -0.42f, -0.26f, 0.21f, 0.19f, 0.54f, 0.68f, 0.54f, 0.66f, 0.0f, 0.98f, 0.88f, 0.60f);
    // Small curved polycarbonate/carbon windscreen lip at front of cockpit
    add_taper_box(v, 0.24f, 0.36f, 0.19f, 0.16f, 0.54f, 0.59f, 0.55f, 0.58f, 3.0f, 0.90f, 0.82f, 0.60f);

    // Driver shoulders & HANS device inside cockpit (Mat 3 dark carbon/nomex)
    add_taper_box(v, -0.24f, 0.04f, 0.17f, 0.15f, 0.42f, 0.53f, 0.42f, 0.51f, 3.0f, 0.62f, 0.52f, 0.35f);

    // Carbon F1 steering wheel + steering column inside cockpit
    add_hex(v,
            {-0.125f, 0.475f, 0.18f}, {0.125f, 0.475f, 0.18f}, {0.115f, 0.565f, 0.21f}, {-0.115f, 0.565f, 0.21f},
            {-0.125f, 0.475f, 0.21f}, {0.125f, 0.475f, 0.21f}, {0.115f, 0.565f, 0.24f}, {-0.115f, 0.565f, 0.24f},
            3.0f, 0.80f, 0.72f, 0.45f);
    add_strut(v, {0.0f, 0.51f, 0.22f}, {0.0f, 0.50f, 0.38f}, 0.018f, 0.018f, 3.0f, 0.55f, 6);

    // Side mirrors on slim stalks (right built, then mirrored to left)
    const size_t mir_start = v.size();
    add_strut(v, {0.26f, 0.54f, 0.32f}, {0.42f, 0.60f, 0.36f}, 0.008f, 0.012f, 3.0f, 0.78f, 6);
    add_hex(v,
            {0.37f, 0.585f, 0.315f}, {0.48f, 0.595f, 0.325f}, {0.475f, 0.648f, 0.335f}, {0.37f, 0.642f, 0.325f},
            {0.38f, 0.592f, 0.390f}, {0.465f, 0.600f, 0.380f}, {0.460f, 0.642f, 0.385f}, {0.38f, 0.638f, 0.392f},
            1.0f, 1.0f, 0.90f, 0.68f);
    // Dark mirror glass facing rearward (-Z)
    push_flat_quad(v, {0.470f, 0.598f, 0.312f}, {0.378f, 0.590f, 0.310f},
                      {0.378f, 0.638f, 0.320f}, {0.466f, 0.644f, 0.322f}, 7.0f, 0.95f);
    mirror_x_tris(v, mir_start);
}

// 3. Smooth UV-sphere driver helmet (16x10, Mat 6) with team racing stripe + proud curved dark mirror visor (Mat 7).
void add_driver_helmet(std::vector<Vertex>& v) {
    constexpr int kLon = 16;
    constexpr int kLat = 10;
    const V3 c{0.0f, 0.655f, -0.09f};
    const float rx = 0.128f, ry = 0.136f, rz = 0.152f;

    auto pt = [&](float phi, float theta, float pad) -> V3 {
        const float cp = std::cos(phi), sp = std::sin(phi);
        const float ct = std::cos(theta), st = std::sin(theta);
        return {c.x + (rx + pad) * cp * st, c.y + (ry + pad) * sp, c.z + (rz + pad) * cp * ct};
    };
    auto nrm = [&](float phi, float theta) -> V3 {
        const float cp = std::cos(phi), sp = std::sin(phi);
        const float ct = std::cos(theta), st = std::sin(theta);
        return norm({cp * st / rx, sp / ry, cp * ct / rz});
    };

    // 16 x 10 UV-sphere helmet shell (Mat 6)
    for (int i = 0; i < kLat; i++) {
        const float phi0 = -0.5f * kPi + (float)i * kPi / (float)kLat;
        const float phi1 = -0.5f * kPi + (float)(i + 1) * kPi / (float)kLat;
        const float v0 = (float)i / (float)kLat * 2.0f - 1.0f;
        const float v1 = (float)(i + 1) / (float)kLat * 2.0f - 1.0f;
        const float ao0 = 0.65f + 0.35f * (0.5f + 0.5f * std::sin(phi0));
        const float ao1 = 0.65f + 0.35f * (0.5f + 0.5f * std::sin(phi1));
        for (int j = 0; j < kLon; j++) {
            const float th0 = (float)j * kTwoPi / (float)kLon;
            const float th1 = (float)(j + 1) * kTwoPi / (float)kLon;
            // u = sin(theta) so |u| < 0.18 defines a clean centered racing stripe front-to-back over crown
            const float u0 = std::sin(th0), u1 = std::sin(th1);
            const V3 p00 = pt(phi0, th0, 0.0f), p01 = pt(phi0, th1, 0.0f);
            const V3 p11 = pt(phi1, th1, 0.0f), p10 = pt(phi1, th0, 0.0f);
            const V3 n00 = nrm(phi0, th0), n01 = nrm(phi0, th1);
            const V3 n11 = nrm(phi1, th1), n10 = nrm(phi1, th0);
            Vertex va{p00.x, p00.y, p00.z, n00.x, n00.y, n00.z, 6.0f, ao0, u0, v0};
            Vertex vb{p01.x, p01.y, p01.z, n01.x, n01.y, n01.z, 6.0f, ao0, u1, v0};
            Vertex vc{p11.x, p11.y, p11.z, n11.x, n11.y, n11.z, 6.0f, ao1, u1, v1};
            Vertex vd{p10.x, p10.y, p10.z, n10.x, n10.y, n10.z, 6.0f, ao1, u0, v1};
            if (i > 0) push_tri_v(v, va, vb, vc);
            if (i + 1 < kLat) push_tri_v(v, va, vc, vd);
        }
    }

    // Proud curved dark mirror visor shield (8 x 2 quads across front +-64 deg, Mat 7)
    constexpr int kVSeg = 8, kVRow = 2;
    const float phi_lo = -0.10f, phi_hi = 0.34f;
    const float th_lim = 1.12f;
    for (int i = 0; i < kVRow; i++) {
        const float phi0 = phi_lo + (phi_hi - phi_lo) * (float)i / (float)kVRow;
        const float phi1 = phi_lo + (phi_hi - phi_lo) * (float)(i + 1) / (float)kVRow;
        for (int j = 0; j < kVSeg; j++) {
            const float th0 = -th_lim + 2.0f * th_lim * (float)j / (float)kVSeg;
            const float th1 = -th_lim + 2.0f * th_lim * (float)(j + 1) / (float)kVSeg;
            const V3 p00 = pt(phi0, th0, 0.005f), p01 = pt(phi0, th1, 0.005f);
            const V3 p11 = pt(phi1, th1, 0.005f), p10 = pt(phi1, th0, 0.005f);
            const V3 n00 = nrm(phi0, th0), n01 = nrm(phi0, th1);
            const V3 n11 = nrm(phi1, th1), n10 = nrm(phi1, th0);
            Vertex va{p00.x, p00.y, p00.z, n00.x, n00.y, n00.z, 7.0f, 1.0f, 0.0f, 0.0f};
            Vertex vb{p01.x, p01.y, p01.z, n01.x, n01.y, n01.z, 7.0f, 1.0f, 1.0f, 0.0f};
            Vertex vc{p11.x, p11.y, p11.z, n11.x, n11.y, n11.z, 7.0f, 1.0f, 1.0f, 1.0f};
            Vertex vd{p10.x, p10.y, p10.z, n10.x, n10.y, n10.z, 7.0f, 1.0f, 0.0f, 1.0f};
            push_tri_v(v, va, vb, vc);
            push_tri_v(v, va, vc, vd);
        }
    }
}

// 4. Tall sculpted roll-hoop airbox with dark intake + coke-bottle engine cover + iconic FIA T-cam pod.
void add_airbox_engine_cover(std::vector<Vertex>& v) {
    struct CovStation {
        float z;
        float y_peak, y_sh, y_mid, y_lo, y_bot;
        float x_sh, x_mid, x_lo, x_bot;
        float u;
    };
    static constexpr CovStation kCov[] = {
        // z       y_pk   y_sh   y_mid  y_lo   y_bot  x_sh   x_mid  x_lo   x_bot  u
        {-1.80f,  0.31f, 0.28f, 0.22f, 0.14f, 0.09f, 0.03f, 0.07f, 0.09f, 0.08f, 0.00f},
        {-1.50f,  0.44f, 0.39f, 0.30f, 0.16f, 0.08f, 0.04f, 0.11f, 0.14f, 0.12f, 0.18f},
        {-1.18f,  0.58f, 0.52f, 0.40f, 0.19f, 0.07f, 0.05f, 0.14f, 0.18f, 0.15f, 0.38f},
        {-0.86f,  0.73f, 0.66f, 0.50f, 0.22f, 0.07f, 0.06f, 0.17f, 0.22f, 0.18f, 0.58f},
        {-0.56f,  0.86f, 0.80f, 0.56f, 0.26f, 0.07f, 0.08f, 0.21f, 0.25f, 0.20f, 0.78f},
        {-0.38f,  0.94f, 0.88f, 0.59f, 0.28f, 0.07f, 0.095f, 0.23f, 0.26f, 0.21f, 0.90f},
        {-0.24f,  0.935f, 0.875f, 0.58f, 0.28f, 0.07f, 0.095f, 0.22f, 0.25f, 0.20f, 1.00f},
    };
    std::vector<LoftRing> rings;
    rings.reserve(sizeof(kCov) / sizeof(kCov[0]));
    for (const auto& s : kCov) {
        LoftRing r;
        r.u_coord = s.u;
        r.pts = {
            { 0.0f,  s.y_peak, s.z},   // 0 dorsal crest
            { s.x_sh, s.y_sh,  s.z},   // 1 right upper arch
            { s.x_mid,s.y_mid, s.z},   // 2 right mid shoulder
            { s.x_lo, s.y_lo,  s.z},   // 3 right lower waist
            { s.x_bot,s.y_bot, s.z},   // 4 right bottom
            { 0.0f,  s.y_bot,  s.z},   // 5 bottom center
            {-s.x_bot,s.y_bot, s.z},   // 6 left bottom
            {-s.x_lo, s.y_lo,  s.z},   // 7 left lower waist
            {-s.x_mid,s.y_mid, s.z},   // 8 left mid shoulder
            {-s.x_sh, s.y_sh,  s.z},   // 9 left upper arch
        };
        r.ao = {1.00f, 0.96f, 0.88f, 0.74f, 0.50f, 0.40f, 0.50f, 0.74f, 0.88f, 0.96f};
        rings.push_back(std::move(r));
    }
    add_loft(v, rings, 0.0f, true, true, 3.0f, 0.0f);

    // Dark recessed roll-hoop airbox intake opening (Mat 9) framed cleanly on the front of the roll-hoop
    constexpr int kInSeg = 10;
    const V3 in_c{0.0f, 0.825f, -0.236f};
    const float in_rx = 0.078f, in_ry = 0.076f;
    V3 in_ring[kInSeg];
    for (int i = 0; i < kInSeg; i++) {
        const float a = (float)i * kTwoPi / (float)kInSeg;
        in_ring[i] = {in_c.x + in_rx * std::sin(a), in_c.y + in_ry * std::cos(a), in_c.z};
    }
    for (int i = 0; i < kInSeg; i++) {
        const int j = (i + 1) % kInSeg;
        // Front (+Z) outward normal: (center, j, i)
        push_flat_tri(v, in_c, in_ring[j], in_ring[i], 9.0f, 0.25f);
    }

    // Iconic FIA T-cam pod mounted atop the roll-hoop airbox
    add_taper_box(v, -0.34f, -0.26f, 0.014f, 0.014f, 0.92f, 1.025f, 0.92f, 1.025f, 3.0f, 0.95f, 0.85f, 0.65f);
    add_taper_box(v, -0.35f, -0.25f, 0.125f, 0.120f, 1.015f, 1.048f, 1.015f, 1.048f, 2.0f, 1.0f, 0.95f, 0.75f);
}

// 5. Sculpted 2006 undercut sidepods sweeping into coke-bottle rear + dark radiator intakes + bargeboards & winglets.
void add_sidepods_and_aero(std::vector<Vertex>& v) {
    const size_t start = v.size();

    // Right (+X) undercut sidepod loft (7 stations x 8 perimeter points, mirrored cleanly to -X)
    struct PodStation {
        float z;
        float x_in, x_top, x_out, x_cut, x_bot;
        float y_top, y_sh, y_mid, y_cut, y_bot;
        float u;
    };
    static constexpr PodStation kPod[] = {
        // z       x_in   x_top  x_out  x_cut  x_bot  y_top  y_sh   y_mid  y_cut  y_bot  u
        {-1.56f,  0.08f, 0.14f, 0.17f, 0.15f, 0.12f, 0.16f, 0.15f, 0.12f, 0.08f, 0.055f, 0.00f},
        {-1.26f,  0.12f, 0.27f, 0.32f, 0.26f, 0.22f, 0.25f, 0.23f, 0.17f, 0.10f, 0.055f, 0.16f},
        {-0.92f,  0.16f, 0.42f, 0.47f, 0.38f, 0.34f, 0.36f, 0.34f, 0.24f, 0.12f, 0.055f, 0.34f},
        {-0.52f,  0.20f, 0.54f, 0.60f, 0.48f, 0.44f, 0.45f, 0.43f, 0.31f, 0.14f, 0.058f, 0.55f},
        {-0.10f,  0.22f, 0.61f, 0.67f, 0.52f, 0.48f, 0.50f, 0.47f, 0.34f, 0.15f, 0.060f, 0.76f},
        { 0.22f,  0.23f, 0.62f, 0.67f, 0.53f, 0.48f, 0.50f, 0.47f, 0.34f, 0.16f, 0.062f, 0.91f},
        { 0.40f,  0.24f, 0.59f, 0.63f, 0.52f, 0.46f, 0.48f, 0.46f, 0.34f, 0.20f, 0.105f, 1.00f},
    };
    std::vector<LoftRing> rings;
    rings.reserve(sizeof(kPod) / sizeof(kPod[0]));
    for (const auto& s : kPod) {
        LoftRing r;
        r.u_coord = s.u;
        // Clockwise around +Z: inner-top -> outer-top -> outer-mid -> deep undercut -> outer-bot -> inner-bot -> inner-mid
        r.pts = {
            {s.x_in,  s.y_top, s.z},
            {s.x_top, s.y_sh,  s.z},
            {s.x_out, s.y_mid, s.z},
            {s.x_cut, s.y_cut, s.z},
            {s.x_bot, s.y_bot, s.z},
            {s.x_in,  s.y_bot, s.z},
            {s.x_in,  s.y_mid, s.z},
        };
        r.ao = {0.92f, 1.00f, 0.90f, 0.62f, 0.44f, 0.36f, 0.65f};
        rings.push_back(std::move(r));
    }
    add_loft(v, rings, 0.0f, true, true, 3.0f, 0.0f);

    // Recessed dark radiator intake opening on front (+Z) of sidepod (Mat 9)
    push_flat_quad(v,
                   {0.31f, 0.22f, 0.404f}, {0.59f, 0.24f, 0.404f},
                   {0.58f, 0.44f, 0.404f}, {0.29f, 0.45f, 0.404f}, 9.0f, 0.22f);

    // 2006 exhaust chimney outlet pod on upper sidepod rear
    add_offset_box(v, 0.34f, 0.36f, -0.78f, -0.52f, 0.42f, 0.50f, 0.46f, 0.53f, 0.055f, 0.055f, 1.0f, 0.96f, 0.85f, 0.65f);
    push_flat_quad(v, {0.38f, 0.44f, -0.784f}, {0.30f, 0.44f, -0.784f},
                      {0.30f, 0.49f, -0.784f}, {0.38f, 0.49f, -0.784f}, 9.0f, 0.25f);

    // 2006 sculpted aero bargeboards (curved twin turning vanes ahead of sidepod)
    add_hex(v,
            {0.47f, 0.055f, 0.44f}, {0.49f, 0.055f, 0.44f}, {0.50f, 0.34f, 0.44f}, {0.48f, 0.34f, 0.44f},
            {0.32f, 0.060f, 0.94f}, {0.34f, 0.060f, 0.94f}, {0.34f, 0.25f, 0.94f}, {0.32f, 0.25f, 0.94f},
            3.0f, 0.85f, 0.80f, 0.45f);
    // Secondary forward bargeboard fin / footplate
    add_hex(v,
            {0.34f, 0.048f, 0.48f}, {0.49f, 0.048f, 0.48f}, {0.49f, 0.064f, 0.48f}, {0.34f, 0.064f, 0.48f},
            {0.25f, 0.050f, 0.92f}, {0.35f, 0.050f, 0.92f}, {0.35f, 0.064f, 0.92f}, {0.25f, 0.064f, 0.92f},
            1.0f, 0.82f, 0.72f, 0.40f);

    // 2006 sidepod winglets & rear flip-ups (iconic mid-2000s aero furniture)
    add_hex(v,
            {0.50f, 0.38f, -0.82f}, {0.65f, 0.40f, -0.82f}, {0.65f, 0.42f, -0.82f}, {0.50f, 0.40f, -0.82f},
            {0.54f, 0.41f, -0.58f}, {0.67f, 0.43f, -0.58f}, {0.67f, 0.45f, -0.58f}, {0.54f, 0.43f, -0.58f},
            1.0f, 1.0f, 0.90f, 0.60f);
    // Vertical winglet tip fence
    add_hex(v,
            {0.64f, 0.36f, -0.84f}, {0.66f, 0.36f, -0.84f}, {0.66f, 0.56f, -0.84f}, {0.64f, 0.56f, -0.84f},
            {0.65f, 0.39f, -0.58f}, {0.67f, 0.39f, -0.58f}, {0.67f, 0.53f, -0.58f}, {0.65f, 0.53f, -0.58f},
            2.0f, 1.0f, 0.92f, 0.65f);

    mirror_x_tris(v, start);
}

// 6. 2006 curved spoon front wing (+-0.72m) with twin upper flaps, sculpted endplates, and slim carbon nose pylons.
void add_front_wing(std::vector<Vertex>& v) {
    // Spoon elevation profile: low in center (y=0.072m), curving up toward endplates (y=0.128m at x=+-0.70m).
    auto spoon_y = [](float x) -> float {
        const float t = std::clamp(std::fabs(x) / 0.70f, 0.0f, 1.0f);
        const float s = t * t * (3.0f - 2.0f * t);
        return 0.072f + 0.056f * s;
    };

    // Mainplane across 6 spanwise segments (-0.70 .. +0.70)
    static constexpr float kSpanX[7] = {-0.70f, -0.48f, -0.24f, 0.0f, 0.24f, 0.48f, 0.70f};
    for (int i = 0; i < 6; i++) {
        const float x0 = kSpanX[i], x1 = kSpanX[i + 1];
        const float y0 = spoon_y(x0), y1 = spoon_y(x1);
        // Subtle nose-forward sweep in center
        const float z_le0 = 2.31f - 0.06f * std::fabs(x0) / 0.70f;
        const float z_le1 = 2.31f - 0.06f * std::fabs(x1) / 0.70f;
        const float z_te = 1.96f;
        const float mat = (i == 2 || i == 3) ? 0.0f : 1.0f;
        add_hex(v,
                {x0, y0 + 0.015f, z_te},  {x1, y1 + 0.015f, z_te},  {x1, y1 + 0.042f, z_te},  {x0, y0 + 0.042f, z_te},
                {x0, y0,          z_le0}, {x1, y1,          z_le1}, {x1, y1 + 0.024f, z_le1}, {x0, y0 + 0.024f, z_le0},
                mat, 1.0f, 0.90f, 0.50f);
    }

    // Right outboard twin upper cascade flaps + sculpted endplate + carbon nose pylon (mirrored to left)
    const size_t r_start = v.size();
    static constexpr float kFlapX[4] = {0.16f, 0.34f, 0.52f, 0.70f};
    for (int i = 0; i < 3; i++) {
        const float x0 = kFlapX[i], x1 = kFlapX[i + 1];
        const float y0 = spoon_y(x0), y1 = spoon_y(x1);
        // Upper flap 1
        add_hex(v,
                {x0, y0 + 0.072f, 1.92f}, {x1, y1 + 0.072f, 1.92f}, {x1, y1 + 0.094f, 1.92f}, {x0, y0 + 0.094f, 1.92f},
                {x0, y0 + 0.042f, 2.08f}, {x1, y1 + 0.042f, 2.08f}, {x1, y1 + 0.062f, 2.08f}, {x0, y0 + 0.062f, 2.08f},
                0.0f, 1.0f, 0.92f, 0.62f);
        // Steeper upper flap 2 (Gurney cascade)
        add_hex(v,
                {x0, y0 + 0.118f, 1.85f}, {x1, y1 + 0.118f, 1.85f}, {x1, y1 + 0.136f, 1.85f}, {x0, y0 + 0.136f, 1.85f},
                {x0, y0 + 0.088f, 1.95f}, {x1, y1 + 0.088f, 1.95f}, {x1, y1 + 0.104f, 1.95f}, {x0, y0 + 0.104f, 1.95f},
                2.0f, 1.0f, 0.94f, 0.70f);
    }

    // Sculpted front wing endplate at x = +0.715m + lower footplate
    add_hex(v,
            {0.700f, 0.078f, 1.84f}, {0.722f, 0.078f, 1.84f}, {0.722f, 0.285f, 1.84f}, {0.700f, 0.285f, 1.84f},
            {0.700f, 0.082f, 2.27f}, {0.722f, 0.082f, 2.27f}, {0.722f, 0.220f, 2.27f}, {0.700f, 0.220f, 2.27f},
            0.0f, 1.0f, 0.92f, 0.62f);
    add_hex(v,
            {0.660f, 0.068f, 1.85f}, {0.730f, 0.068f, 1.85f}, {0.730f, 0.084f, 1.85f}, {0.660f, 0.084f, 1.85f},
            {0.660f, 0.072f, 2.26f}, {0.730f, 0.072f, 2.26f}, {0.730f, 0.086f, 2.26f}, {0.660f, 0.086f, 2.26f},
            3.0f, 0.85f, 0.75f, 0.45f);

    // Slim carbon nose pylon connecting raised nose underside to spoon mainplane
    add_hex(v,
            {0.058f, 0.095f, 1.99f}, {0.074f, 0.095f, 1.99f}, {0.068f, 0.205f, 1.99f}, {0.052f, 0.205f, 1.99f},
            {0.052f, 0.085f, 2.20f}, {0.066f, 0.085f, 2.20f}, {0.060f, 0.190f, 2.20f}, {0.046f, 0.190f, 2.20f},
            3.0f, 0.82f, 0.78f, 0.55f);

    mirror_x_tris(v, r_start);
}

// 7. Tall 2006 multi-element rear wing (+-0.50m, y=0.72..0.96m) + upper flap + beam wing + endplates + twin pylons.
void add_rear_wing(std::vector<Vertex>& v) {
    // Mainplane (y = 0.72..0.79m)
    add_hex(v,
            {-0.49f, 0.745f, -2.14f}, {0.49f, 0.745f, -2.14f}, {0.49f, 0.785f, -2.14f}, {-0.49f, 0.785f, -2.14f},
            {-0.49f, 0.720f, -1.89f}, {0.49f, 0.720f, -1.89f}, {0.49f, 0.755f, -1.89f}, {-0.49f, 0.755f, -1.89f},
            1.0f, 1.0f, 0.90f, 0.65f);

    // Steeper upper high-downforce flap (y = 0.80..0.96m)
    add_hex(v,
            {-0.49f, 0.925f, -2.30f}, {0.49f, 0.925f, -2.30f}, {0.49f, 0.958f, -2.30f}, {-0.49f, 0.958f, -2.30f},
            {-0.49f, 0.805f, -2.10f}, {0.49f, 0.805f, -2.10f}, {0.49f, 0.835f, -2.10f}, {-0.49f, 0.835f, -2.10f},
            0.0f, 1.0f, 0.94f, 0.72f);

    // Lower carbon beam wing above crash structure (y = 0.34..0.41m)
    add_hex(v,
            {-0.49f, 0.365f, -2.12f}, {0.49f, 0.365f, -2.12f}, {0.49f, 0.402f, -2.12f}, {-0.49f, 0.402f, -2.12f},
            {-0.49f, 0.340f, -1.94f}, {0.49f, 0.340f, -1.94f}, {0.49f, 0.372f, -1.94f}, {-0.49f, 0.372f, -1.94f},
            3.0f, 0.82f, 0.75f, 0.48f);

    // Right endplate + accent trim band + central carbon pylon (mirrored cleanly to left)
    const size_t r_start = v.size();
    // Upper endplate
    add_hex(v,
            {0.488f, 0.62f, -2.32f}, {0.508f, 0.62f, -2.32f}, {0.508f, 0.975f, -2.32f}, {0.488f, 0.975f, -2.32f},
            {0.488f, 0.62f, -1.86f}, {0.508f, 0.62f, -1.86f}, {0.508f, 0.960f, -1.86f}, {0.488f, 0.960f, -1.86f},
            0.0f, 1.0f, 0.94f, 0.72f);
    // Lower endplate extension down to diffuser/beam wing
    add_hex(v,
            {0.488f, 0.27f, -2.28f}, {0.508f, 0.27f, -2.28f}, {0.508f, 0.62f, -2.32f}, {0.488f, 0.62f, -2.32f},
            {0.488f, 0.31f, -1.90f}, {0.508f, 0.31f, -1.90f}, {0.508f, 0.62f, -1.86f}, {0.488f, 0.62f, -1.86f},
            0.0f, 0.95f, 0.88f, 0.55f);
    // Twin central carbon rear wing pylon
    add_hex(v,
            {0.050f, 0.24f, -2.06f}, {0.066f, 0.24f, -2.06f}, {0.066f, 0.74f, -2.06f}, {0.050f, 0.74f, -2.06f},
            {0.050f, 0.26f, -1.90f}, {0.066f, 0.26f, -1.90f}, {0.066f, 0.74f, -1.90f}, {0.050f, 0.74f, -1.90f},
            3.0f, 0.82f, 0.75f, 0.52f);

    mirror_x_tris(v, r_start);
}

// 8. Rounded-shoulder 2006 grooved tire (24 radial segments, 3-ring rounded shoulder profile, Mat 4)
//    + recessed 13" metallic alloy rim (Mat 5) with rotating 7-spoke pattern + center locknut.
void add_f1_wheel(std::vector<Vertex>& v, float cx, float cy, float cz, float r, float w) {
    constexpr int kRad = 24;
    const float r_rim = 0.176f;
    const float hw = w * 0.5f;

    // 10-point axial profile from -X recessed rim -> sidewall -> 3-ring rounded shoulder/tread -> +X recessed rim.
    // Smooth outward winding: cross(T_profile, T_theta) points strictly outward on every single band.
    struct WProf {
        float ax;     // X offset from cx
        float rad;    // radial distance from wheel axis
        float ao;
        float nr, nx; // outward profile normal (radial, axial)
    };
    const WProf prof[10] = {
        {-hw + 0.052f, r_rim,        0.52f, -1.00f,  0.00f},   // 0: -X inner rim barrel
        {-hw + 0.008f, r_rim,        0.78f,  0.18f, -0.98f},   // 1: -X rim lip / sidewall root
        {-hw - 0.004f, r * 0.855f,   0.84f,  0.28f, -0.96f},   // 2: -X sidewall bulge
        {-w * 0.435f,  r * 0.972f,   0.92f,  0.76f, -0.65f},   // 3: -X rounded shoulder (ring 1)
        {-w * 0.330f,  r * 1.000f,   0.98f,  0.99f, -0.14f},   // 4: tread left crown (ring 2)
        { w * 0.330f,  r * 1.000f,   0.98f,  0.99f,  0.14f},   // 5: tread right crown (ring 3)
        { w * 0.435f,  r * 0.972f,   0.92f,  0.76f,  0.65f},   // 6: +X rounded shoulder
        { hw + 0.004f, r * 0.855f,   0.84f,  0.28f,  0.96f},   // 7: +X sidewall bulge
        { hw - 0.008f, r_rim,        0.78f,  0.18f,  0.98f},   // 8: +X rim lip / sidewall root
        { hw - 0.052f, r_rim,        0.52f, -1.00f,  0.00f},   // 9: +X inner rim barrel
    };
    // Per-band material & v-coordinate range:
    //   bands 0 & 8: alloy rim barrel (Mat 5, u = 2.0 -> machined lip)
    //   bands 1 & 7: tire sidewall (Mat 4, v in [2.02, 2.98] -> spinning brand arcs)
    //   bands 2 & 6: rounded outer shoulder (Mat 4, |v| in [1.00, 1.14] -> smooth shoulder rubber)
    //   bands 3..5:  grooved tread (Mat 4, v in [-1.00, +1.00] -> 4 FIA longitudinal grooves at +-0.21, +-0.62)
    static constexpr float kBandMat[9] = { 5.0f, 4.0f,  4.0f,  4.0f,  4.0f, 4.0f, 4.0f, 4.0f, 5.0f };
    static constexpr float kBandV0[9]  = { 0.0f, 2.02f,-1.14f,-1.00f,-0.76f,0.76f,1.00f,2.98f,0.0f };
    static constexpr float kBandV1[9]  = { 0.0f, 2.98f,-1.00f,-0.76f, 0.76f,1.00f,1.14f,2.02f,0.0f };

    for (int b = 0; b < 9; b++) {
        const float bmat = kBandMat[b];
        const float v0 = kBandV0[b], v1 = kBandV1[b];
        for (int i = 0; i < kRad; i++) {
            const float th0 = (float)i * kTwoPi / (float)kRad;
            const float th1 = (float)(i + 1) * kTwoPi / (float)kRad;
            const float c0 = std::cos(th0), s0 = std::sin(th0);
            const float c1 = std::cos(th1), s1 = std::sin(th1);

            auto make_v = [&](int idx, float c, float s, float u_enc, float v_val) -> Vertex {
                const WProf& pf = prof[idx];
                const V3 p{cx + pf.ax, cy + pf.rad * s, cz + pf.rad * c};
                // Crisp crease on recessed alloy rim barrels (bands 0 & 8): strictly inward radial normal.
                const float nr = (b == 0 || b == 8) ? -1.0f : pf.nr;
                const float nx = (b == 0 || b == 8) ?  0.0f : pf.nx;
                const V3 n = norm({nx, nr * s, nr * c});
                // Ground-contact AO: darken bottom of tire near y = 0
                const float g_ao = pf.ao * (0.58f + 0.42f * std::clamp(p.y / (2.0f * r), 0.0f, 1.0f));
                return {p.x, p.y, p.z, n.x, n.y, n.z, bmat, g_ao, u_enc, v_val};
            };

            const float u0 = (bmat == 5.0f) ? 2.0f : th0;
            const float u1 = (bmat == 5.0f) ? 2.0f : th1;
            Vertex va = make_v(b,     c0, s0, u0, v0);
            Vertex vb = make_v(b + 1, c0, s0, u0, v1);
            Vertex vc = make_v(b + 1, c1, s1, u1, v1);
            Vertex vd = make_v(b,     c1, s1, u1, v0);
            push_tri_v(v, va, vb, vc);
            push_tri_v(v, va, vc, vd);
        }
    }

    // Recessed 13" metallic alloy rim discs (-X face and +X face, Mat 5).
    // Local (u, v) = (cos(theta), sin(theta)) = (z_rel / r_rim, y_rel / r_rim) for rotating 7-spoke + locknut!
    const float x_neg = cx - hw + 0.052f;
    const float x_pos = cx + hw - 0.052f;
    for (int i = 0; i < kRad; i++) {
        const float th0 = (float)i * kTwoPi / (float)kRad;
        const float th1 = (float)(i + 1) * kTwoPi / (float)kRad;
        const float c0 = std::cos(th0), s0 = std::sin(th0);
        const float c1 = std::cos(th1), s1 = std::sin(th1);

        // -X rim disc (outward normal -X)
        Vertex cn{x_neg, cy, cz, -1.0f, 0.0f, 0.0f, 5.0f, 0.85f, 0.0f, 0.0f};
        Vertex n0{x_neg, cy + r_rim * s0, cz + r_rim * c0, -1.0f, 0.0f, 0.0f, 5.0f, 0.72f, c0, s0};
        Vertex n1{x_neg, cy + r_rim * s1, cz + r_rim * c1, -1.0f, 0.0f, 0.0f, 5.0f, 0.72f, c1, s1};
        push_tri_v(v, cn, n1, n0);

        // +X rim disc (outward normal +X)
        Vertex cp{x_pos, cy, cz, 1.0f, 0.0f, 0.0f, 5.0f, 0.85f, 0.0f, 0.0f};
        Vertex p0{x_pos, cy + r_rim * s0, cz + r_rim * c0, 1.0f, 0.0f, 0.0f, 5.0f, 0.72f, c0, s0};
        Vertex p1{x_pos, cy + r_rim * s1, cz + r_rim * c1, 1.0f, 0.0f, 0.0f, 5.0f, 0.72f, c1, s1};
        push_tri_v(v, cp, p0, p1);
    }
}

// 9. Exposed carbon double-wishbone suspension A-arms, pushrods, and brake ducts connecting chassis to all 4 uprights.
void add_suspension(std::vector<Vertex>& v) {
    const size_t start = v.size();

    // Front-right suspension (monocoque -> upright inside FR wheel at x=+0.58, z=+1.50)
    add_strut(v, {0.17f, 0.42f, 1.66f}, {0.58f, 0.42f, 1.50f}, 0.011f, 0.018f, 3.0f, 0.76f);  // upper A-arm front
    add_strut(v, {0.22f, 0.44f, 1.24f}, {0.58f, 0.42f, 1.50f}, 0.011f, 0.018f, 3.0f, 0.74f);  // upper A-arm rear
    add_strut(v, {0.14f, 0.20f, 1.68f}, {0.58f, 0.22f, 1.50f}, 0.012f, 0.018f, 3.0f, 0.62f);  // lower A-arm front
    add_strut(v, {0.19f, 0.19f, 1.22f}, {0.58f, 0.22f, 1.50f}, 0.012f, 0.018f, 3.0f, 0.60f);  // lower A-arm rear
    add_strut(v, {0.17f, 0.47f, 1.38f}, {0.56f, 0.23f, 1.50f}, 0.010f, 0.010f, 3.0f, 0.78f);  // diagonal pushrod
    add_strut(v, {0.16f, 0.31f, 1.56f}, {0.58f, 0.32f, 1.54f}, 0.008f, 0.010f, 3.0f, 0.70f);  // steering track-rod

    // Rear-right suspension (gearbox -> upright inside RR wheel at x=+0.54, z=-1.48)
    add_strut(v, {0.13f, 0.40f, -1.22f}, {0.54f, 0.43f, -1.48f}, 0.011f, 0.018f, 3.0f, 0.72f); // upper A-arm front
    add_strut(v, {0.11f, 0.36f, -1.72f}, {0.54f, 0.43f, -1.48f}, 0.011f, 0.018f, 3.0f, 0.72f); // upper A-arm rear
    add_strut(v, {0.13f, 0.15f, -1.22f}, {0.54f, 0.21f, -1.48f}, 0.012f, 0.018f, 3.0f, 0.56f); // lower A-arm front
    add_strut(v, {0.11f, 0.16f, -1.72f}, {0.54f, 0.21f, -1.48f}, 0.012f, 0.018f, 3.0f, 0.56f); // lower A-arm rear
    add_strut(v, {0.12f, 0.42f, -1.36f}, {0.53f, 0.22f, -1.48f}, 0.010f, 0.010f, 3.0f, 0.72f); // diagonal pushrod
    add_strut(v, {0.12f, 0.27f, -1.48f}, {0.55f, 0.33f, -1.48f}, 0.016f, 0.016f, 3.0f, 0.60f); // rear driveshaft

    mirror_x_tris(v, start);
}

std::vector<Vertex> build_f1_mesh() {
    std::vector<Vertex> v;
    v.reserve(12500);
    add_floor_and_diffuser(v);
    add_nose_monocoque_cockpit(v);
    add_driver_helmet(v);
    add_airbox_engine_cover(v);
    add_sidepods_and_aero(v);
    add_front_wing(v);
    add_rear_wing(v);
    add_f1_wheel(v, -0.73f, 0.330f,  1.50f, 0.330f, 0.34f);   // FL
    add_f1_wheel(v,  0.73f, 0.330f,  1.50f, 0.330f, 0.34f);   // FR
    add_f1_wheel(v, -0.71f, 0.338f, -1.48f, 0.338f, 0.38f);   // RL
    add_f1_wheel(v,  0.71f, 0.338f, -1.48f, 0.338f, 0.38f);   // RR
    add_suspension(v);
    return v;
}

void mul_mat4(const float* a, const float* b, float* out) {
    for (int col = 0; col < 4; col++) {
        for (int row = 0; row < 4; row++) {
            float sum = 0.0f;
            for (int k = 0; k < 4; k++) sum += a[k * 4 + row] * b[col * 4 + k];
            out[col * 4 + row] = sum;
        }
    }
}

float det3_mat4(const float* m) {
    return m[0] * (m[5] * m[10] - m[6] * m[9])
         - m[4] * (m[1] * m[10] - m[2] * m[9])
         + m[8] * (m[1] * m[6]  - m[2] * m[5]);
}

void transform_dir3(const float* m, const float w[3], float out[3]) {
    float x = m[0] * w[0] + m[4] * w[1] + m[8]  * w[2];
    float y = m[1] * w[0] + m[5] * w[1] + m[9]  * w[2];
    float z = m[2] * w[0] + m[6] * w[1] + m[10] * w[2];
    const float len = std::sqrt(x * x + y * y + z * z);
    if (len > 1e-6f) { x /= len; y /= len; z /= len; }
    out[0] = x; out[1] = y; out[2] = z;
}

GLuint compile_shader(GLenum type, const char* src) {
    GLuint s = glCreateShader(type);
    glShaderSource(s, 1, &src, nullptr);
    glCompileShader(s);
    GLint ok = 0;
    glGetShaderiv(s, GL_COMPILE_STATUS, &ok);
    if (!ok) {
        char log[512] = {};
        glGetShaderInfoLog(s, sizeof(log), nullptr, log);
        LOG_W("practice_ghost: shader compile failed: %s", log);
        glDeleteShader(s);
        return 0;
    }
    return s;
}

GLuint link_program(const char* vs_src, const char* fs_src) {
    GLuint vs = compile_shader(GL_VERTEX_SHADER, vs_src);
    GLuint fs = compile_shader(GL_FRAGMENT_SHADER, fs_src);
    if (!vs || !fs) {
        if (vs) glDeleteShader(vs);
        if (fs) glDeleteShader(fs);
        return 0;
    }
    GLuint prog = glCreateProgram();
    glAttachShader(prog, vs);
    glAttachShader(prog, fs);
    glLinkProgram(prog);
    glDeleteShader(vs);
    glDeleteShader(fs);
    GLint linked = 0;
    glGetProgramiv(prog, GL_LINK_STATUS, &linked);
    if (!linked) {
        char log[512] = {};
        glGetProgramInfoLog(prog, sizeof(log), nullptr, log);
        LOG_W("practice_ghost: program link failed: %s", log);
        glDeleteProgram(prog);
        return 0;
    }
    return prog;
}

struct GlState {
    // Pass 1: Ground contact shadow
    GLuint sh_prog = 0;
    GLuint sh_vao = 0;
    GLuint sh_vbo = 0;
    GLint sh_loc_mvp = -1;
    // Pass 2: Solid 2006 F1 car
    GLuint car_prog = 0;
    GLuint car_vao = 0;
    GLuint car_vbo = 0;
    GLint car_loc_mvp = -1;
    GLint car_loc_mv = -1;
    GLint car_loc_sun = -1;
    GLint car_loc_up = -1;
    GLint car_loc_pri = -1;
    GLint car_loc_sec = -1;
    GLint car_loc_acc = -1;
    GLint car_loc_metal = -1;
    GLint car_loc_wheel = -1;
    GLsizei car_vert_count = 0;
    bool init_tried = false;
    bool ok = false;
};
GlState g_gl;

void ensure_gl() {
    if (g_gl.init_tried) return;
    g_gl.init_tried = true;

    // Pass 1: Soft 5-lobe elliptical ground contact shadow quad (y = 0.012m, x = +-1.12, z = -2.42..+2.42)
    static constexpr const char* kShVS =
        "#version 300 es\n"
        "precision highp float;\n"
        "layout(location = 0) in vec3 a_pos;\n"
        "uniform mat4 u_mvp;\n"
        "out vec2 v_xz;\n"
        "void main() {\n"
        "    v_xz = a_pos.xz;\n"
        "    gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
        "}\n";
    static constexpr const char* kShFS =
        "#version 300 es\n"
        "precision highp float;\n"
        "in vec2 v_xz;\n"
        "out vec4 o_col;\n"
        "float lobe(vec2 p, vec2 c, vec2 r, float k, float s) {\n"
        "    vec2 d = (p - c) / r;\n"
        "    return s * exp(-k * dot(d, d));\n"
        "}\n"
        "void main() {\n"
        "    float b  = lobe(v_xz, vec2( 0.00, -0.04), vec2(0.66, 2.02), 1.85, 0.72);\n"
        "    float fl = lobe(v_xz, vec2(-0.73,  1.50), vec2(0.26, 0.44), 2.30, 0.66);\n"
        "    float fr = lobe(v_xz, vec2( 0.73,  1.50), vec2(0.26, 0.44), 2.30, 0.66);\n"
        "    float rl = lobe(v_xz, vec2(-0.71, -1.48), vec2(0.29, 0.46), 2.30, 0.68);\n"
        "    float rr = lobe(v_xz, vec2( 0.71, -1.48), vec2(0.29, 0.46), 2.30, 0.68);\n"
        "    float sh = 1.0 - (1.0 - b) * (1.0 - fl) * (1.0 - fr) * (1.0 - rl) * (1.0 - rr);\n"
        "    float ex = 1.0 - smoothstep(0.80, 1.0, abs(v_xz.x) / 1.12);\n"
        "    float ez = 1.0 - smoothstep(0.84, 1.0, abs(v_xz.y) / 2.42);\n"
        "    sh = clamp(sh * ex * ez, 0.0, 0.78);\n"
        "    o_col = vec4(0.015, 0.018, 0.024, sh);\n"
        "}\n";

    // Pass 2: 100% Solid Opaque PBR-Lite 2006 F1 Car Shader
    static constexpr const char* kCarVS =
        "#version 300 es\n"
        "precision highp float;\n"
        "layout(location = 0) in vec3 a_pos;\n"
        "layout(location = 1) in vec3 a_normal;\n"
        "layout(location = 2) in vec4 a_mat;\n"
        "uniform mat4 u_mvp;\n"
        "uniform mat4 u_mv;\n"
        "out vec3 v_nrm;\n"
        "out vec3 v_view_pos;\n"
        "out vec4 v_mat;\n"
        "void main() {\n"
        "    vec4 vp = u_mv * vec4(a_pos, 1.0);\n"
        "    v_view_pos = vp.xyz;\n"
        "    v_nrm = mat3(u_mv) * a_normal;\n"
        "    v_mat = a_mat;\n"
        "    gl_Position = u_mvp * vec4(a_pos, 1.0);\n"
        "}\n";
    static constexpr const char* kCarFS =
        "#version 300 es\n"
        "precision highp float;\n"
        "in vec3 v_nrm;\n"
        "in vec3 v_view_pos;\n"
        "in vec4 v_mat;\n"
        "uniform vec3 u_sun_view;\n"
        "uniform vec3 u_up_view;\n"
        "uniform vec3 u_pri;\n"
        "uniform vec3 u_sec;\n"
        "uniform vec3 u_acc;\n"
        "uniform float u_metal;\n"
        "uniform float u_wheel_angle;\n"
        "out vec4 o_col;\n"
        "void main() {\n"
        "    vec3 N = normalize(v_nrm);\n"
        "    vec3 V = normalize(-v_view_pos);\n"
        "    vec3 L = normalize(u_sun_view);\n"
        "    vec3 U = normalize(u_up_view);\n"
        "    vec3 H = normalize(L + V);\n"
        "    float ndv = max(dot(N, V), 0.001);\n"
        "    float ndl = max(dot(N, L), 0.0);\n"
        "    float ndh = max(dot(N, H), 0.0);\n"
        "    float hdv = max(dot(H, V), 0.0);\n"
        "    vec3 R = reflect(-V, N);\n"
        "\n"
        "    int mid = int(v_mat.x + 0.5);\n"
        "    float ao = clamp(v_mat.y, 0.12, 1.0);\n"
        "    float u = v_mat.z;\n"
        "    float v = v_mat.w;\n"
        "\n"
        "    vec3 albedo = u_pri;\n"
        "    float roughness = mix(0.24, 0.11, u_metal);\n"
        "    float metallic = u_metal;\n"
        "    float clearcoat = 1.0;\n"
        "    vec3 emissive = vec3(0.0);\n"
        "\n"
        "    if (mid == 0) {\n"
        "        // Primary painted bodywork with crisp nose/flank livery accent stripes\n"
        "        if (u >= 0.0) {\n"
        "            float nose_tip = smoothstep(0.91, 0.94, u);\n"
        "            float side_band = (1.0 - smoothstep(0.03, 0.06, abs(v - 0.22))) +\n"
        "                              (1.0 - smoothstep(0.03, 0.06, abs(v - 0.78)));\n"
        "            float stripe = clamp(side_band * smoothstep(0.08, 0.20, u) * (1.0 - smoothstep(0.84, 0.92, u)), 0.0, 1.0);\n"
        "            albedo = mix(u_pri, u_sec, clamp(nose_tip + stripe * 0.85, 0.0, 1.0));\n"
        "            float pin = (1.0 - smoothstep(0.008, 0.018, abs(v - 0.17))) +\n"
        "                        (1.0 - smoothstep(0.008, 0.018, abs(v - 0.83)));\n"
        "            albedo = mix(albedo, u_acc, clamp(pin * 0.75 * smoothstep(0.15, 0.30, u), 0.0, 1.0));\n"
        "        }\n"
        "    } else if (mid == 1) {\n"
        "        albedo = u_sec;\n"
        "        roughness = 0.22;\n"
        "        metallic = u_metal * 0.40;\n"
        "        clearcoat = 0.90;\n"
        "    } else if (mid == 2) {\n"
        "        albedo = u_acc;\n"
        "        roughness = 0.20;\n"
        "        metallic = 0.15;\n"
        "        clearcoat = 0.92;\n"
        "    } else if (mid == 3) {\n"
        "        // Exposed 2x2 diagonal twill carbon fiber\n"
        "        float fw = fwidth(u) + fwidth(v);\n"
        "        float fade = clamp(1.0 - fw * 18.0, 0.0, 1.0);\n"
        "        float weave = 0.5 + 0.5 * sin(u * 90.0 + v * 90.0) * sin(u * 90.0 - v * 90.0);\n"
        "        albedo = vec3(0.026, 0.028, 0.033) * (1.0 + 0.42 * weave * fade);\n"
        "        roughness = 0.36;\n"
        "        metallic = 0.18;\n"
        "        clearcoat = 0.32;\n"
        "    } else if (mid == 4) {\n"
        "        // 2006 FIA grooved tire rubber\n"
        "        albedo = vec3(0.026, 0.027, 0.030);\n"
        "        roughness = 0.76;\n"
        "        metallic = 0.0;\n"
        "        clearcoat = 0.0;\n"
        "        if (v <= 1.15) {\n"
        "            // 4 longitudinal FIA tread grooves across tread width v in [-1, +1]\n"
        "            float av = abs(v);\n"
        "            float g1 = 1.0 - smoothstep(0.024, 0.050, abs(av - 0.21));\n"
        "            float g2 = 1.0 - smoothstep(0.024, 0.050, abs(av - 0.62));\n"
        "            float groove = max(g1, g2);\n"
        "            albedo *= (1.0 - 0.72 * groove);\n"
        "            ao *= (1.0 - 0.55 * groove);\n"
        "            roughness = mix(0.64, 0.94, groove);\n"
        "        } else {\n"
        "            // Sidewall with spinning white brand arcs\n"
        "            float r_sw = v - 2.0;\n"
        "            float ang = u + u_wheel_angle;\n"
        "            float ring = 1.0 - smoothstep(0.06, 0.13, abs(r_sw - 0.50));\n"
        "            float arc = smoothstep(0.55, 0.74, abs(cos(ang)));\n"
        "            float letters = smoothstep(-0.25, 0.35, sin(ang * 26.0));\n"
        "            float brand = ring * arc * (0.45 + 0.55 * letters);\n"
        "            albedo = mix(albedo, vec3(0.50, 0.52, 0.56), brand * 0.78);\n"
        "            roughness = mix(0.78, 0.52, brand);\n"
        "        }\n"
        "    } else if (mid == 5) {\n"
        "        // Recessed 13-inch metallic alloy rim with rotating 7-spoke pattern + center locknut\n"
        "        float r = length(vec2(u, v));\n"
        "        clearcoat = 0.25;\n"
        "        if (r > 1.05) {\n"
        "            albedo = vec3(0.54, 0.56, 0.60);\n"
        "            roughness = 0.26;\n"
        "            metallic = 0.88;\n"
        "        } else if (r > 0.86) {\n"
        "            albedo = vec3(0.64, 0.66, 0.70);\n"
        "            roughness = 0.20;\n"
        "            metallic = 0.92;\n"
        "        } else if (r < 0.21) {\n"
        "            float hex_core = smoothstep(0.09, 0.12, r);\n"
        "            albedo = mix(vec3(0.08, 0.09, 0.11), mix(vec3(0.72, 0.14, 0.10), u_acc, 0.45), hex_core);\n"
        "            roughness = 0.24;\n"
        "            metallic = 0.85;\n"
        "        } else {\n"
        "            float ang = atan(v, u) + u_wheel_angle;\n"
        "            float sp_w = cos(7.0 * ang);\n"
        "            float spoke = smoothstep(0.24 - 0.10 * r, 0.44 - 0.10 * r, sp_w);\n"
        "            vec3 rotor = vec3(0.032, 0.035, 0.042);\n"
        "            float caliper = smoothstep(-0.18, -0.32, u) * (1.0 - smoothstep(0.32, 0.46, abs(v))) * smoothstep(0.42, 0.55, r);\n"
        "            rotor = mix(rotor, vec3(0.35, 0.22, 0.04), caliper * 0.7);\n"
        "            vec3 alloy = vec3(0.55, 0.57, 0.62);\n"
        "            albedo = mix(rotor, alloy, spoke);\n"
        "            roughness = mix(0.56, 0.26, spoke);\n"
        "            metallic = mix(0.40, 0.88, spoke);\n"
        "            ao *= mix(0.35, 1.0, spoke);\n"
        "        }\n"
        "    } else if (mid == 6) {\n"
        "        // Driver helmet shell with bold team racing stripe & chin trim\n"
        "        float crown_stripe = 1.0 - smoothstep(0.14, 0.20, abs(u));\n"
        "        float chin_band = 1.0 - smoothstep(-0.24, -0.14, v);\n"
        "        albedo = mix(vec3(0.92, 0.93, 0.95), u_pri, chin_band);\n"
        "        albedo = mix(albedo, u_acc, crown_stripe * 0.92);\n"
        "        roughness = 0.15;\n"
        "        metallic = 0.18;\n"
        "        clearcoat = 1.0;\n"
        "    } else if (mid == 7) {\n"
        "        // Dark curved mirror visor / mirror glass\n"
        "        albedo = vec3(0.015, 0.022, 0.036);\n"
        "        roughness = 0.06;\n"
        "        metallic = 0.68;\n"
        "        clearcoat = 1.0;\n"
        "    } else if (mid == 8) {\n"
        "        // Glowing ruby FIA rear rain light\n"
        "        float led = 0.70 + 0.30 * (1.0 - smoothstep(0.0, 0.65, length(vec2(u, v) - 0.5)));\n"
        "        albedo = vec3(0.45, 0.01, 0.01);\n"
        "        roughness = 0.16;\n"
        "        metallic = 0.10;\n"
        "        clearcoat = 0.85;\n"
        "        emissive = vec3(2.60, 0.08, 0.04) * led;\n"
        "    } else {\n"
        "        // Mat 9: Deep recessed dark intake / cockpit cavity\n"
        "        albedo = vec3(0.012, 0.013, 0.016);\n"
        "        roughness = 0.92;\n"
        "        metallic = 0.0;\n"
        "        clearcoat = 0.0;\n"
        "        ao *= 0.32;\n"
        "    }\n"
        "\n"
        "    // Direct world-fixed sun (GGX PBR-lite)\n"
        "    vec3 sun_col = vec3(2.85, 2.72, 2.48);\n"
        "    vec3 diff_col = albedo * (1.0 - metallic);\n"
        "    vec3 F0 = mix(vec3(0.04), albedo, metallic);\n"
        "    vec3 F = F0 + (1.0 - F0) * pow(1.0 - hdv, 5.0);\n"
        "    float a = roughness * roughness;\n"
        "    float a2 = a * a;\n"
        "    float denom = ndh * ndh * (a2 - 1.0) + 1.0;\n"
        "    float D = a2 / (3.14159265 * denom * denom + 1e-5);\n"
        "    float k = (roughness + 1.0);\n"
        "    k = (k * k) * 0.125;\n"
        "    float G = (ndl / (ndl * (1.0 - k) + k + 1e-5)) * (ndv / (ndv * (1.0 - k) + k + 1e-5));\n"
        "    vec3 spec = (D * G * F) / (4.0 * ndl * ndv + 1e-4);\n"
        "    vec3 col = (diff_col / 3.14159265 + spec) * sun_col * ndl;\n"
        "\n"
        "    // Hemisphere sky / asphalt ground IBL\n"
        "    float up_f = dot(N, U) * 0.5 + 0.5;\n"
        "    vec3 sky_col = vec3(0.42, 0.58, 0.86);\n"
        "    vec3 gnd_col = vec3(0.14, 0.14, 0.15);\n"
        "    col += diff_col * mix(gnd_col, sky_col, up_f) * ao;\n"
        "\n"
        "    // Procedural horizon-band environment reflection for metallic paint, rims & clearcoat\n"
        "    float r_up = dot(R, U);\n"
        "    vec3 env_sky = mix(vec3(0.75, 0.82, 0.92), vec3(0.22, 0.44, 0.82), smoothstep(0.0, 0.65, r_up));\n"
        "    vec3 env_gnd = mix(vec3(0.24, 0.24, 0.26), vec3(0.08, 0.08, 0.09), smoothstep(0.0, 0.55, -r_up));\n"
        "    float horiz_band = exp(-abs(r_up) * 14.0);\n"
        "    vec3 env_col = (r_up >= 0.0 ? env_sky : env_gnd) + vec3(0.55, 0.56, 0.58) * horiz_band;\n"
        "    float r_sun = max(dot(R, L), 0.0);\n"
        "    env_col += sun_col * pow(r_sun, mix(64.0, 8.0, roughness)) * (1.0 - roughness) * 0.45;\n"
        "    vec3 F_ibl = F0 + (max(vec3(1.0 - roughness), F0) - F0) * pow(1.0 - ndv, 5.0);\n"
        "    col += env_col * F_ibl * mix(0.25, 1.0, ao);\n"
        "\n"
        "    // Automotive Fresnel clearcoat layer\n"
        "    if (clearcoat > 0.01) {\n"
        "        float cc_f = (0.04 + 0.96 * pow(1.0 - ndv, 5.0)) * clearcoat;\n"
        "        float cc_spec = pow(ndh, 160.0) * 1.45 * ndl * clearcoat;\n"
        "        col += env_col * cc_f * (0.45 + 0.55 * ao) + sun_col * cc_spec * 0.35;\n"
        "    }\n"
        "\n"
        "    col += emissive;\n"
        "\n"
        "    // ACES filmic tonemap + linear-to-sRGB gamma\n"
        "    col = clamp((col * (2.51 * col + 0.03)) / (col * (2.43 * col + 0.59) + 0.14), 0.0, 1.0);\n"
        "    col = pow(col, vec3(1.0 / 2.2));\n"
        "    o_col = vec4(col, 1.0);\n"
        "}\n";

    GLuint sh_prog = link_program(kShVS, kShFS);
    GLuint car_prog = link_program(kCarVS, kCarFS);
    if (!sh_prog || !car_prog) {
        if (sh_prog) glDeleteProgram(sh_prog);
        if (car_prog) glDeleteProgram(car_prog);
        return;
    }

    // Upload ground contact shadow quad (y = 0.012m, x = +-1.12, z = -2.42..+2.42)
    static constexpr float kShadowQuad[18] = {
        -1.12f, 0.012f, -2.42f,   1.12f, 0.012f, -2.42f,   1.12f, 0.012f,  2.42f,
        -1.12f, 0.012f, -2.42f,   1.12f, 0.012f,  2.42f,  -1.12f, 0.012f,  2.42f,
    };
    g_gl.sh_prog = sh_prog;
    g_gl.sh_loc_mvp = glGetUniformLocation(sh_prog, "u_mvp");
    glGenVertexArrays(1, &g_gl.sh_vao);
    glGenBuffers(1, &g_gl.sh_vbo);
    glBindVertexArray(g_gl.sh_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_gl.sh_vbo);
    glBufferData(GL_ARRAY_BUFFER, sizeof(kShadowQuad), kShadowQuad, GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, 3 * sizeof(float), (void*)0);

    // Build and upload static 2006 F1 car VBO (10 floats / 40 bytes per vertex)
    const std::vector<Vertex> mesh = build_f1_mesh();
    g_gl.car_prog = car_prog;
    g_gl.car_loc_mvp = glGetUniformLocation(car_prog, "u_mvp");
    g_gl.car_loc_mv = glGetUniformLocation(car_prog, "u_mv");
    g_gl.car_loc_sun = glGetUniformLocation(car_prog, "u_sun_view");
    g_gl.car_loc_up = glGetUniformLocation(car_prog, "u_up_view");
    g_gl.car_loc_pri = glGetUniformLocation(car_prog, "u_pri");
    g_gl.car_loc_sec = glGetUniformLocation(car_prog, "u_sec");
    g_gl.car_loc_acc = glGetUniformLocation(car_prog, "u_acc");
    g_gl.car_loc_metal = glGetUniformLocation(car_prog, "u_metal");
    g_gl.car_loc_wheel = glGetUniformLocation(car_prog, "u_wheel_angle");
    g_gl.car_vert_count = (GLsizei)mesh.size();

    glGenVertexArrays(1, &g_gl.car_vao);
    glGenBuffers(1, &g_gl.car_vbo);
    glBindVertexArray(g_gl.car_vao);
    glBindBuffer(GL_ARRAY_BUFFER, g_gl.car_vbo);
    glBufferData(GL_ARRAY_BUFFER, (GLsizeiptr)(mesh.size() * sizeof(Vertex)), mesh.data(), GL_STATIC_DRAW);
    glEnableVertexAttribArray(0);
    glVertexAttribPointer(0, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)0);
    glEnableVertexAttribArray(1);
    glVertexAttribPointer(1, 3, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)(3 * sizeof(float)));
    glEnableVertexAttribArray(2);
    glVertexAttribPointer(2, 4, GL_FLOAT, GL_FALSE, sizeof(Vertex), (void*)(6 * sizeof(float)));

    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    g_gl.ok = true;
}

struct Livery {
    float pri[3];
    float sec[3];
    float acc[3];
    float metal;
};

// 8 Authentic 2006 Formula 1 Liveries (sRGB colors converted to linear for ACES PBR pipeline).
Livery ghost_livery(float color_idx) {
    struct RawLivery { float pri[3], sec[3], acc[3], metal; };
    static constexpr RawLivery kLiveries[8] = {
        // 0: Ferrari 248 F1 (Rosso Corsa / Marlboro White / Scuderia Yellow)
        {{0.86f, 0.05f, 0.04f}, {0.95f, 0.95f, 0.96f}, {0.98f, 0.80f, 0.06f}, 0.22f},
        // 1: Renault R26 (Mild Seven Sky Blue / Championship Yellow / Deep Navy)
        {{0.14f, 0.62f, 0.88f}, {0.98f, 0.80f, 0.04f}, {0.04f, 0.14f, 0.42f}, 0.28f},
        // 2: McLaren MP4-21 (Mirror Chrome Silver / Rocket Red / Carbon Charcoal)
        {{0.78f, 0.81f, 0.85f}, {0.92f, 0.07f, 0.09f}, {0.10f, 0.11f, 0.13f}, 0.88f},
        // 3: Honda RA106 (Championship White / Lucky Strike Crimson / Gold)
        {{0.94f, 0.95f, 0.96f}, {0.84f, 0.07f, 0.09f}, {0.90f, 0.72f, 0.18f}, 0.20f},
        // 4: Williams FW28 (Royal Navy Blue / Crisp White / RBS Cyan)
        {{0.05f, 0.16f, 0.52f}, {0.94f, 0.95f, 0.97f}, {0.12f, 0.58f, 0.92f}, 0.32f},
        // 5: Toyota TF106 (Pure White / Toyota Motorsport Red / Silver Grey)
        {{0.95f, 0.95f, 0.96f}, {0.88f, 0.06f, 0.08f}, {0.60f, 0.63f, 0.67f}, 0.20f},
        // 6: BMW Sauber F1.06 (Alpine White / BMW Motorsport Blue / M-Red)
        {{0.94f, 0.95f, 0.97f}, {0.06f, 0.24f, 0.66f}, {0.88f, 0.10f, 0.14f}, 0.30f},
        // 7: Red Bull RB2 (Deep Metallic Navy / Red Bull Crimson / Sunburst Yellow)
        {{0.05f, 0.09f, 0.26f}, {0.86f, 0.08f, 0.14f}, {0.98f, 0.78f, 0.06f}, 0.48f},
    };
    const int idx = ((int)std::llround((double)color_idx) % 8 + 8) % 8;
    const RawLivery& src = kLiveries[idx];
    Livery out;
    auto to_lin = [](float c) { return std::pow(std::clamp(c, 0.0f, 1.0f), 2.2f); };
    for (int k = 0; k < 3; k++) {
        out.pri[k] = to_lin(src.pri[k]);
        out.sec[k] = to_lin(src.sec[k]);
        out.acc[k] = to_lin(src.acc[k]);
    }
    out.metal = src.metal;
    return out;
}
#endif

// One clock for the browser thread (pushes) and the render thread (playout): timeOrigin + performance.now().
double now_ms() {
#ifdef __EMSCRIPTEN__
    return emscripten_get_now();
#else
    return 0.0;
#endif
}

float wrap_pi(float a) {
    constexpr float kPi = 3.14159265358979f, kTwoPi = 6.28318530718f;
    if (!std::isfinite(a)) return 0.0f;
    a = std::fmod(a + kPi, kTwoPi);
    if (a < 0) a += kTwoPi;
    return a - kPi;
}
float lerp_angle(float a, float b, float u) { return a + wrap_pi(b - a) * u; }

// heading (yaw about +Y, 0 = +Z), pitch (nose up), speed (m/s along it) -> world velocity
void snap_velocity(const Snap& s, float v[3]) {
    const float cp = std::cos(s.pitch);
    v[0] = s.speed * std::sin(s.yaw) * cp;
    v[1] = s.speed * std::sin(s.pitch);
    v[2] = s.speed * std::cos(s.yaw) * cp;
}

// Hermite tangent at ring[k]: the reported velocity where it agrees with the path (speed > ~3 m/s, same direction
// and size as the centred chord), else the chord itself (spins, reversing, bad speed readings).
void tangent(const Snap* r, int n, int k, float out[3]) {
    const Snap& a = r[std::max(0, k - 1)];
    const Snap& b = r[std::min(n - 1, k + 1)];
    const double dt = (b.t - a.t) * 0.001;
    float chord[3] = {0, 0, 0};
    if (dt > 1e-4) {
        chord[0] = (float)((b.x - a.x) / dt), chord[1] = (float)((b.y - a.y) / dt), chord[2] = (float)((b.z - a.z) / dt);
    }
    float vs[3];
    snap_velocity(r[k], vs);
    const float cl = std::sqrt(chord[0] * chord[0] + chord[1] * chord[1] + chord[2] * chord[2]);
    const float sl = std::fabs(r[k].speed);
    float w = std::clamp((sl - 3.0f) / 7.0f, 0.0f, 1.0f) * 0.75f;
    if (cl > 0.5f && sl > 0.5f) {
        const float cosang = (chord[0] * vs[0] + chord[1] * vs[1] + chord[2] * vs[2]) / (cl * sl);
        if (cosang < 0.8f || sl > cl * 1.5f + 2.0f || sl < cl * 0.67f - 2.0f) w = 0.0f;
    } else if (cl <= 0.5f) {
        w = sl < 0.5f ? 0.0f : w;
    }
    for (int i = 0; i < 3; i++) out[i] = vs[i] * w + chord[i] * (1.0f - w);
}

// Pose of g at sender time T (ms): Hermite between the bracketing snapshots, or a bounded (<= 250 ms) dead reckoning
// past the newest one with the speed decaying (tau 300 ms). false when the ring is empty.
bool eval_ghost(const SnapGhost& g, double T, GhostPose& out, float vel[3]) {
    if (g.count <= 0) return false;
    Snap r[16];
    const int n = g.count;
    for (int i = 0; i < n; i++) r[i] = g.ring[(g.head - n + i) & 15];   // oldest first
    const Snap* a = &r[0];
    float pos[3], v[3] = {0, 0, 0};
    float yaw, pitch, roll, speed;
    if (n == 1 || T <= r[0].t) {
        pos[0] = a->x, pos[1] = a->y, pos[2] = a->z;
        yaw = a->yaw, pitch = a->pitch, roll = a->roll, speed = a->speed;
        if (n > 1) tangent(r, n, 0, v);
    } else if (T >= r[n - 1].t) {
        const Snap& l = r[n - 1];
        tangent(r, n, n - 1, v);
        constexpr double kTau = 0.300;
        const double dt = std::min(T - l.t, 250.0) * 0.001;
        const float k = (float)(kTau * (1.0 - std::exp(-dt / kTau)));
        pos[0] = l.x + v[0] * k, pos[1] = l.y + v[1] * k, pos[2] = l.z + v[2] * k;
        const float decay = (float)std::exp(-dt / kTau);
        for (float& c : v) c *= decay;
        yaw = l.yaw, pitch = l.pitch, roll = l.roll, speed = l.speed * decay;
    } else {
        int k = 0;
        while (k + 1 < n - 1 && r[k + 1].t <= T) k++;
        const Snap &p0 = r[k], &p1 = r[k + 1];
        const double h_ms = std::max(p1.t - p0.t, 1e-3);
        const float h = (float)(h_ms * 0.001);
        const float u = (float)std::clamp((T - p0.t) / h_ms, 0.0, 1.0);
        float v0[3], v1[3];
        tangent(r, n, k, v0);
        tangent(r, n, k + 1, v1);
        const float u2 = u * u, u3 = u2 * u;
        const float h00 = 2 * u3 - 3 * u2 + 1, h10 = u3 - 2 * u2 + u, h01 = -2 * u3 + 3 * u2, h11 = u3 - u2;
        const float d00 = 6 * u2 - 6 * u, d10 = 3 * u2 - 4 * u + 1, d01 = -6 * u2 + 6 * u, d11 = 3 * u2 - 2 * u;
        const float P0[3] = {p0.x, p0.y, p0.z}, P1[3] = {p1.x, p1.y, p1.z};
        for (int i = 0; i < 3; i++) {
            pos[i] = h00 * P0[i] + h10 * h * v0[i] + h01 * P1[i] + h11 * h * v1[i];
            v[i] = (d00 * P0[i] + d10 * h * v0[i] + d01 * P1[i] + d11 * h * v1[i]) / h;
        }
        yaw = lerp_angle(p0.yaw, p1.yaw, u);
        pitch = lerp_angle(p0.pitch, p1.pitch, u);
        roll = lerp_angle(p0.roll, p1.roll, u);
        speed = p0.speed + (p1.speed - p0.speed) * u;
    }
    if (!std::isfinite(pos[0]) || !std::isfinite(pos[1]) || !std::isfinite(pos[2])) return false;
    out.x = pos[0], out.y = pos[1], out.z = pos[2];
    out.yaw = yaw, out.pitch = pitch, out.roll = roll, out.speed = speed;
    out.color_idx = (float)((g.id - 1) & 7);
    std::memcpy(vel, v, sizeof(v));
    return true;
}

// F1CE_PRACTICE_LOG=1: the largest per-frame deviation from smooth motion (|dp - v dt|) of a ghost above 10 m/s,
// printed every 5 s (the old 2-point lerp jumped 1.38 m; the bar is < 0.2 m).
struct JumpStat { double max_jump = 0, max_raw = 0, window_start = 0; u64 frames = 0; };
JumpStat g_jump;
// One render-thread step of a snapshot ghost at local time now (ms, g_ghost_mtx held): the spline at now - offset - D,
// plus a correction that absorbs a late packet's snap and fades in ~120 ms. false: nothing to draw.
bool playout(SnapGhost& g, double now, bool log, GhostPose& p) {
    if (g.count <= 0 || now - g.last_recv > 4000.0) return false;
    // Playout at sender time now - L, L = offset + D. L slews instead of stepping (a new lowest transit or a new D would
    // move a fast car by metres in one frame): up fast (tau 0.4 s, so a slower path stops extrapolation soon), down slow
    // (tau 2 s); playout runs a few % off real time while it adapts.
    const double target = std::clamp(g.interval * 1.5 + 2.5 * g.jitter, 65.0, 220.0);
    const double fdt = g.drawn_valid ? std::clamp(now - g.drawn_t, 0.0, 100.0) : 0.0;
    const double want = g.offset + target;
    if (!g.drawn_valid) g.lat = want;
    else g.lat += (want - g.lat) * std::min(1.0, fdt / (want > g.lat ? 400.0 : 2000.0));
    g.delay = g.lat - g.offset;
    float v[3];
    if (!eval_ghost(g, now - g.lat, p, v)) return false;
    const float raw[3] = {p.x, p.y, p.z};
    float pos[3] = {p.x, p.y, p.z};
    if (g.drawn_valid && fdt > 0.0) {
        const float dts = (float)(fdt * 0.001);
        g.wheel_angle = std::fmod(g.wheel_angle + p.speed * dts / 0.33f, 6.28318530718f);
        if (!std::isfinite(g.wheel_angle)) g.wheel_angle = 0.0f;
        // the correction fades with tau 120 ms but at most 6 m/s (0.1 m per 60 Hz frame), so a big one glides
        const float cl = std::sqrt(g.corr[0] * g.corr[0] + g.corr[1] * g.corr[1] + g.corr[2] * g.corr[2]);
        const float fade = cl > 1e-6f ? std::min(cl * (1.0f - std::exp(-dts / 0.12f)), 6.0f * dts) / cl : 0.0f;
        float e[3], err2 = 0.0f;
        for (int k = 0; k < 3; k++) {
            g.corr[k] -= g.corr[k] * fade;
            // the spline against its own smooth motion since the last frame: nonzero when a late packet reshaped it
            e[k] = g.raw[k] + g.drawn_v[k] * dts - raw[k];
            err2 += e[k] * e[k];
        }
        // a spline step > 5 cm: absorb it, then let it fade (~120 ms); > 8 m is a teleport (reset, pit): snap
        if (err2 >= 8.0f * 8.0f) for (float& c : g.corr) c = 0.0f;
        else if (err2 > 0.05f * 0.05f) for (int k = 0; k < 3; k++) g.corr[k] += e[k];
        for (int k = 0; k < 3; k++) pos[k] = raw[k] + g.corr[k];
        if (log && std::fabs(p.speed) > 10.0f) {
            float j_raw = 0.0f, j_drawn = 0.0f;
            for (int k = 0; k < 3; k++) {
                const float dr = raw[k] - g.raw[k] - g.drawn_v[k] * dts;
                const float dd = pos[k] - g.drawn[k] - g.drawn_v[k] * dts;
                j_raw += dr * dr, j_drawn += dd * dd;
            }
            g_jump.max_raw = std::max(g_jump.max_raw, (double)std::sqrt(j_raw));
            g_jump.max_jump = std::max(g_jump.max_jump, (double)std::sqrt(j_drawn));
            g_jump.frames++;
        }
    } else {
        for (float& c : g.corr) c = 0.0f;
    }
    std::memcpy(g.raw, raw, sizeof(raw));
    std::memcpy(g.drawn, pos, sizeof(pos));
    std::memcpy(g.drawn_v, v, sizeof(v));
    g.drawn_t = now;
    g.drawn_valid = true;
    p.x = pos[0], p.y = pos[1], p.z = pos[2];
    p.wheel_angle = g.wheel_angle;
    return true;
}

bool practice_log_on() {
    static const bool on = [] {
        const char* e = getenv("F1CE_PRACTICE_LOG");
        return e && *e && *e != '0';
    }();
    return on;
}

}  // namespace

namespace practice_ghost {

void set_camera(const float* view16, float half_fov, float near_z, float far_z, uint64_t frame) {
    if (!view16) return;
    std::lock_guard<std::mutex> lk(g_cam_mtx);
    std::memcpy(g_cam.view, view16, sizeof(g_cam.view));
    g_cam.half_fov = half_fov;
    g_cam.near_z = near_z;
    g_cam.far_z = far_z;
    g_cam.frame = frame;
    g_cam.valid = true;
}

float* local_pose_buffer() { return g_local_pose_buf; }
float* ghost_input_buffer() { return g_ghost_input_buf; }

bool draw_gl(int ww, int wh) {
#ifdef __EMSCRIPTEN__
    if (ww <= 0 || wh <= 0) return false;
    if (g_ghost_count.load(std::memory_order_acquire) <= 0 && g_snap_count.load(std::memory_order_acquire) <= 0)
        return false;

    CameraSnap cam;
    {
        std::lock_guard<std::mutex> lk(g_cam_mtx);
        cam = g_cam;
    }
    const uint64_t cur_frame = rsx::g_frames_done.load(std::memory_order_relaxed);
    if (!cam.valid || (cur_frame > cam.frame && (cur_frame - cam.frame) > 5)) return false;
    if (!std::isfinite(cam.half_fov) || cam.half_fov <= 0.01f || cam.half_fov >= 1.50f) return false;

    GhostPose list[2 * kMaxGhosts];
    int count = 0;
    int direct_count = 0;
    const double now_draw = now_ms();
    {
        std::lock_guard<std::mutex> lk(g_ghost_mtx);
        direct_count = std::clamp(g_ghost_count.load(std::memory_order_relaxed), 0, kMaxGhosts);
        count = direct_count;
        if (count > 0) std::memcpy(list, g_ghosts, (size_t)count * sizeof(GhostPose));
        // snapshot ghosts: played out at now - D on the sender's clock, D = clamp(1.5 interval + 2.5 jitter, 65, 220)
        const int sn = std::clamp(g_snap_count.load(std::memory_order_relaxed), 0, kMaxGhosts);
        const bool log = practice_log_on();
        for (int i = 0; i < sn; i++) {
            GhostPose p;
            if (playout(g_snap[i], now_draw, log, p)) list[count++] = p;
        }
        if (log && now_draw - g_jump.window_start >= 5000.0) {
            if (g_jump.frames)
                fprintf(stderr, "[practice] ghost max_jump=%.3fm spline=%.3fm delay=%.0fms frames=%llu (speed>10 m/s, 5 s)\n",
                        g_jump.max_jump, g_jump.max_raw, sn ? g_snap[0].delay : 0.0, (unsigned long long)g_jump.frames);
            g_jump = {0.0, 0.0, now_draw, 0};
        }
    }
    if (count <= 0) return false;

    // Accumulate smooth wheel rotation for direct f1ce_practice_set_ghosts() entries.
    static double s_last_direct_ms = 0.0;
    static float s_direct_wheel[kMaxGhosts] = {};
    const float direct_dt = s_last_direct_ms > 0.0
        ? (float)std::clamp((now_draw - s_last_direct_ms) * 0.001, 0.0, 0.1) : 0.0f;
    s_last_direct_ms = now_draw;
    for (int i = 0; i < direct_count; i++) {
        s_direct_wheel[i] = std::fmod(s_direct_wheel[i] + list[i].speed * direct_dt / 0.33f, kTwoPi);
        if (!std::isfinite(s_direct_wheel[i])) s_direct_wheel[i] = 0.0f;
        list[i].wheel_angle = s_direct_wheel[i];
    }

    ensure_gl();
    if (!g_gl.ok) return true;

    // The game's image sits 16:9 inside the window (rsx_gl.cpp present_rect, black bars) unless F1CE_STRETCH=1:
    // draw into that same rectangle with the game's aspect, or ghosts drift off the road on other window shapes.
    static const bool stretch = getenv("F1CE_STRETCH") && atoi(getenv("F1CE_STRETCH")) != 0;
    constexpr double kAspect = 16.0 / 9.0;
    int vx = 0, vy = 0, vw = ww, vh = wh;
    if (!stretch) {
        if ((double)ww / wh > kAspect) { vw = (int)(wh * kAspect + 0.5); vx = (ww - vw) / 2; }
        else { vh = (int)(ww / kAspect + 0.5); vy = (wh - vh) / 2; }
    }
    const float aspect = (float)kAspect;
    glViewport(vx, vy, vw, vh);
    const float near_z = std::max(cam.near_z, 0.05f);
    const float far_z = std::max(cam.far_z, near_z + 10.0f);
    const float f = 1.0f / std::tan(cam.half_fov);

    // Standard OpenGL perspective matrix (camera looks down -Z_gl, w_clip = -z_gl).
    float proj[16] = {};
    proj[0] = f / aspect;
    proj[5] = f;
    proj[10] = (far_z + near_z) / (near_z - far_z);
    proj[11] = -1.0f;
    proj[14] = (2.0f * far_z * near_z) / (near_z - far_z);

    // Guest out+0xC0..0xFC stores row-major V with +Z_view = dot(p - pos, fwd) > 0 in front of camera.
    // As an OpenGL column-major mat4, negating row 2 (indices 2, 6, 10, 14) gives z_gl = -dot(p - pos, fwd).
    float view_gl[16];
    std::memcpy(view_gl, cam.view, sizeof(view_gl));
    view_gl[2] = -view_gl[2];
    view_gl[6] = -view_gl[6];
    view_gl[10] = -view_gl[10];
    view_gl[14] = -view_gl[14];

    // World-fixed sun & sky-up directions transformed into view space (invariant to view_gl handedness).
    static constexpr float kSunWorld[3] = {0.45f, 0.78f, 0.42f};
    static constexpr float kUpWorld[3]  = {0.00f, 1.00f, 0.00f};
    float sun_view[3], up_view[3];
    transform_dir3(view_gl, kSunWorld, sun_view);
    transform_dir3(view_gl, kUpWorld, up_view);

    float mvs[2 * kMaxGhosts][16];
    float mvps[2 * kMaxGhosts][16];
    float dets[2 * kMaxGhosts] = {};
    bool drawable[2 * kMaxGhosts] = {};
    for (int i = 0; i < count; i++) {
        const GhostPose& g = list[i];
        if (!std::isfinite(g.x) || !std::isfinite(g.y) || !std::isfinite(g.z) || !std::isfinite(g.yaw)) continue;
        const float pitch = std::isfinite(g.pitch) ? std::clamp(g.pitch, -0.6f, 0.6f) : 0.0f;
        const float roll = std::isfinite(g.roll) ? std::clamp(g.roll, -0.8f, 0.8f) : 0.0f;
        const float c = std::cos(g.yaw), s = std::sin(g.yaw), cp = std::cos(pitch), sp = std::sin(pitch);
        const float cr = std::cos(roll), sr = std::sin(roll);
        // fwd F = (s cp, sp, c cp); level right R0 = (c, 0, -s); U0 = F x R0; roll turns R0/U0 about F
        // (practice_capture derives pitch/roll from the game's basis the same way: R x U = F, as yaw-only before)
        const float F[3] = {s * cp, sp, c * cp}, R0[3] = {c, 0.0f, -s};
        const float U0[3] = {F[1] * R0[2] - F[2] * R0[1], F[2] * R0[0] - F[0] * R0[2], F[0] * R0[1] - F[1] * R0[0]};
        float R[3], U[3];
        for (int k = 0; k < 3; k++) R[k] = R0[k] * cr + U0[k] * sr, U[k] = U0[k] * cr - R0[k] * sr;
        const float model[16] = {
            R[0], R[1], R[2], 0.0f,
            U[0], U[1], U[2], 0.0f,
            F[0], F[1], F[2], 0.0f,
            g.x, g.y, g.z, 1.0f,
        };
        mul_mat4(view_gl, model, mvs[i]);
        mul_mat4(proj, mvs[i], mvps[i]);
        dets[i] = det3_mat4(mvs[i]);
        drawable[i] = true;
    }

    // Clear FBO 0 depth once at start of draw_gl (disable scissor first so the full depth buffer clears).
    glDisable(GL_SCISSOR_TEST);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glDepthMask(GL_TRUE);
    glClearDepthf(1.0f);
    glClear(GL_DEPTH_BUFFER_BIT);

    // Pass 1 — Ground Contact Shadows (all cars first, soft 5-lobe elliptical AO on asphalt at y = 0.012m).
    glDisable(GL_DEPTH_TEST);
    glDepthMask(GL_FALSE);
    glEnable(GL_BLEND);
    glBlendFuncSeparate(GL_SRC_ALPHA, GL_ONE_MINUS_SRC_ALPHA, GL_ONE, GL_ONE_MINUS_SRC_ALPHA);
    glBlendEquation(GL_FUNC_ADD);
    glDisable(GL_CULL_FACE);
    glUseProgram(g_gl.sh_prog);
    glBindVertexArray(g_gl.sh_vao);
    for (int i = 0; i < count; i++) {
        if (!drawable[i]) continue;
        glUniformMatrix4fv(g_gl.sh_loc_mvp, 1, GL_FALSE, mvps[i]);
        glDrawArrays(GL_TRIANGLES, 0, 6);
    }

    // Pass 2 — Solid Opaque 2006 F1 Cars (100% opaque, depth-tested, backface-culled with per-car det3 winding).
    glEnable(GL_DEPTH_TEST);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glDisable(GL_BLEND);
    glEnable(GL_CULL_FACE);
    glCullFace(GL_BACK);
    glUseProgram(g_gl.car_prog);
    glBindVertexArray(g_gl.car_vao);
    glUniform3fv(g_gl.car_loc_sun, 1, sun_view);
    glUniform3fv(g_gl.car_loc_up, 1, up_view);
    for (int i = 0; i < count; i++) {
        if (!drawable[i]) continue;
        glFrontFace(dets[i] < 0.0f ? GL_CW : GL_CCW);
        const Livery liv = ghost_livery(list[i].color_idx);
        glUniformMatrix4fv(g_gl.car_loc_mvp, 1, GL_FALSE, mvps[i]);
        glUniformMatrix4fv(g_gl.car_loc_mv, 1, GL_FALSE, mvs[i]);
        glUniform3fv(g_gl.car_loc_pri, 1, liv.pri);
        glUniform3fv(g_gl.car_loc_sec, 1, liv.sec);
        glUniform3fv(g_gl.car_loc_acc, 1, liv.acc);
        glUniform1f(g_gl.car_loc_metal, liv.metal);
        glUniform1f(g_gl.car_loc_wheel, list[i].wheel_angle);
        glDrawArrays(GL_TRIANGLES, 0, g_gl.car_vert_count);
    }

    // Leave clean defaults; rsx_gl::flip invalidates its cached VAO/VBO/IBO/program/state after true return.
    glFrontFace(GL_CCW);
    glCullFace(GL_BACK);
    glDisable(GL_CULL_FACE);
    glDisable(GL_DEPTH_TEST);
    glDisable(GL_BLEND);
    glDepthMask(GL_TRUE);
    glDepthFunc(GL_LESS);
    glColorMask(GL_TRUE, GL_TRUE, GL_TRUE, GL_TRUE);
    glBindVertexArray(0);
    glBindBuffer(GL_ARRAY_BUFFER, 0);
    return true;
#else
    (void)ww;
    (void)wh;
    return false;
#endif
}

}  // namespace practice_ghost

extern "C" PG_KEEPALIVE void f1ce_practice_set_active(int on) {
    g_practice_active.store(on ? 1 : 0, std::memory_order_release);
    if (!on) {
        g_ghost_count.store(0, std::memory_order_release);
        std::lock_guard<std::mutex> lk(g_ghost_mtx);
        g_snap_count.store(0, std::memory_order_release);
    }
}

// [x, y, z, yaw, speed, lap, pitch, roll] of the local car. The physics body's rows: +0xB0 right, +0xC0 up, +0xD0
// forward, +0xE0 position. yaw/pitch from the forward row; roll from the up row against the level basis the renderer
// rebuilds (R0 = (cos yaw, 0, -sin yaw), U0 = F x R0), so the sign matches draw_gl whatever the game's handedness.
extern "C" PG_KEEPALIVE int f1ce_practice_local_pose8(float* out8) {
    if (!out8 || g_online_image || !g_practice_active.load(std::memory_order_acquire)) return 0;
    if (!mem::readable(kTrackLogicPtr, 4) || !valid_ram(ld32(kTrackLogicPtr), 4)) return 0;
    if (!mem::readable(kPlayerMgrPtr, 4)) return 0;
    const u32 mgr = ld32(kPlayerMgrPtr);
    if (!valid_ram(mgr, 0x48)) return 0;
    const u32 head = ld32(mgr + 0x44);
    if (!valid_ram(head, 4)) return 0;
    const u32 first = ld32(head);
    if (!first || first == head || !valid_ram(first, 12)) return 0;
    const u32 driver = ld32(first + 8);
    if (!valid_ram(driver, 0x224)) return 0;
    const u32 car_entity = ld32(driver + 0x220);
    if (!valid_ram(car_entity, 0x60)) return 0;
    const u32 phys_car = ld32(car_entity + 0x1C);
    if (!valid_ram(phys_car, 0x3C4)) return 0;

    auto ldf = [](u32 ea) { return std::bit_cast<float>(ld32(ea)); };
    const float x = ldf(phys_car + 0xE0);
    const float y = ldf(phys_car + 0xE4);
    const float z = ldf(phys_car + 0xE8);
    float F[3] = {ldf(phys_car + 0xD0), ldf(phys_car + 0xD4), ldf(phys_car + 0xD8)};
    const float U[3] = {ldf(phys_car + 0xC0), ldf(phys_car + 0xC4), ldf(phys_car + 0xC8)};
    const float speed = ldf(phys_car + 0x3C0);
    if (!std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z) ||
        !std::isfinite(F[0]) || !std::isfinite(F[2]) || !std::isfinite(speed)) return 0;
    if (F[0] * F[0] + F[2] * F[2] < 1e-8f || std::fabs(speed) > 200.0f) return 0;

    const float yaw = std::atan2(F[0], F[2]);
    float pitch = 0.0f, roll = 0.0f;
    const float fl = std::sqrt(F[0] * F[0] + F[1] * F[1] + F[2] * F[2]);
    if (std::isfinite(F[1]) && fl > 0.5f && fl < 2.0f) {
        for (float& c : F) c /= fl;
        pitch = std::asin(std::clamp(F[1], -1.0f, 1.0f));
        const float c = std::cos(yaw), s = std::sin(yaw);
        const float R0[3] = {c, 0.0f, -s};
        const float U0[3] = {F[1] * R0[2] - F[2] * R0[1], F[2] * R0[0] - F[0] * R0[2], F[0] * R0[1] - F[1] * R0[0]};
        const float ul = std::sqrt(U[0] * U[0] + U[1] * U[1] + U[2] * U[2]);
        const float cu = (U[0] * U0[0] + U[1] * U0[1] + U[2] * U0[2]);
        const float su = -(U[0] * R0[0] + U[1] * R0[1] + U[2] * R0[2]);
        // a car sits upright: an up row far from U0 (or not a unit vector) is not trusted, roll stays 0
        if (std::isfinite(ul) && ul > 0.5f && ul < 2.0f && cu > 0.3f * ul) roll = std::atan2(su, cu);
        if (!std::isfinite(pitch) || std::fabs(pitch) > 0.6f) pitch = 0.0f;
        if (!std::isfinite(roll) || std::fabs(roll) > 0.8f) roll = 0.0f;
    }

    out8[0] = x;
    out8[1] = y;
    out8[2] = z;
    out8[3] = yaw;
    out8[4] = speed;
    out8[5] = (float)(s16)ld16(car_entity + 0x5C);
    out8[6] = pitch;
    out8[7] = roll;
    return 1;
}

extern "C" PG_KEEPALIVE int f1ce_practice_local_pose(float* out6) {
    float p[8];
    if (!out6 || !f1ce_practice_local_pose8(p)) return 0;
    std::memcpy(out6, p, 6 * sizeof(float));
    return 1;
}

namespace {
void push_snap(int id, double sender_t, double now, float x, float y, float z, float yaw, float pitch, float roll,
               float speed);
}
// One remote pose as it arrives (index.html, browser thread). sender_t: the sender's performance.now() (ms) when it
// read the pose; recv_ms is the page's arrival time, kept for the API: the offset is measured on now_ms(), the clock
// the render thread plays out on. seq: the sender's counter (an older or repeated one is dropped).
extern "C" PG_KEEPALIVE void f1ce_practice_push_snapshot(int id, double sender_t, double recv_ms, float x, float y,
                                                         float z, float yaw, float pitch, float roll, float speed,
                                                         int lap, int seq) {
    (void)recv_ms, (void)lap, (void)seq;
    if (id <= 0 || !std::isfinite(sender_t) || !std::isfinite(x) || !std::isfinite(y) || !std::isfinite(z)) return;
    if (!g_practice_active.load(std::memory_order_acquire)) return;
    std::lock_guard<std::mutex> lk(g_ghost_mtx);
    push_snap(id, sender_t, now_ms(), x, y, z, yaw, pitch, roll, speed);
}
namespace {
// (g_ghost_mtx held) now: local ms on now_ms()'s clock
void push_snap(int id, double sender_t, double now, float x, float y, float z, float yaw, float pitch, float roll,
               float speed) {
    int n = g_snap_count.load(std::memory_order_relaxed), i = 0;
    while (i < n && g_snap[i].id != id) i++;
    if (i == n) {
        if (n == kMaxGhosts) return;
        g_snap[i] = SnapGhost{};
        g_snap[i].id = id;
        g_snap_count.store(n + 1, std::memory_order_release);
    }
    SnapGhost& g = g_snap[i];
    const double sample = now - sender_t;
    if (g.count > 0) {
        const double ds = sender_t - g.last_sender;
        if (ds <= 0.0 && ds > -2000.0) return;   // reordered or repeated
        if (std::fabs(ds) > 2000.0) {   // a pause (menu, reconnect) or a reloaded sender: start over, no spline across
            g.count = 0;
            g.drawn_valid = false;
        } else {
            const double d = (now - g.last_recv) - ds;
            g.jitter += (std::fabs(d) - g.jitter) / 16.0;
            g.interval += (std::clamp(ds, 10.0, 500.0) - g.interval) / 8.0;
            // lowest transit wins at once; a higher one creeps in (clock drift, a slower route)
            g.offset = sample < g.offset ? sample : g.offset + (sample - g.offset) * 0.01;
        }
    }
    if (g.count == 0) g.offset = sample, g.jitter = 0.0;
    auto fin = [](float a) { return std::isfinite(a) ? a : 0.0f; };
    g.ring[g.head & 15] = {sender_t, x, y, z, wrap_pi(yaw), fin(pitch), fin(roll), fin(speed)};
    g.head = (g.head + 1) & 15;
    g.count = std::min(g.count + 1, 16);
    g.last_recv = now;
    g.last_sender = sender_t;
}

}  // namespace

extern "C" PG_KEEPALIVE void f1ce_practice_remove_ghost(int id) {
    std::lock_guard<std::mutex> lk(g_ghost_mtx);
    const int n = g_snap_count.load(std::memory_order_relaxed);
    for (int i = 0; i < n; i++) {
        if (g_snap[i].id != id) continue;
        g_snap[i] = g_snap[n - 1];
        g_snap_count.store(n - 1, std::memory_order_release);
        return;
    }
}

extern "C" PG_KEEPALIVE void f1ce_practice_set_ghosts(int count, const float* data) {
    if (count <= 0 || !data) {
        g_ghost_count.store(0, std::memory_order_release);
        return;
    }
    const int n = std::min(count, kMaxGhosts);
    std::lock_guard<std::mutex> lk(g_ghost_mtx);
    for (int i = 0; i < n; i++) {
        const float* p = data + i * 6;
        g_ghosts[i] = {p[0], p[1], p[2], p[3], p[4], p[5]};
    }
    g_ghost_count.store(n, std::memory_order_release);
}
