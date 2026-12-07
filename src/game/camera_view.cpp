// The camera's cuts, handed to RT64 so that the frames it draws between the game's own don't draw a cut halfway: a
// camera that cut to another shot pairs nothing across the cut (RT64_SKIP_CAMERA_CUTS), where before the frames between
// drew the world halfway between the two shots.
//
// The game puts its camera into every model's matrix: each modelview it loads is the model's place times the view, and
// its projection is a bare perspective, so RT64 found an identity view in every frame and its cut test saw a camera
// that never moved. RT64's extended view matrix (gEXSetViewMatrixFloat) is for such a game: RT64 takes each world
// matrix as the modelview times that matrix and the view as its inverse, which draws the same picture whatever the
// matrix. Given the inverse of the game's view, every model's matrix was its place in the world, far from the world's
// origin, and RT64's frames between drew the characters' parts at other places and sizes than the game's frames on
// both sides of them, a flicker (Interpolation in docs/architecture.md). So this runs RT64's cut test on the game's view
// itself, and hands RT64 a view that is the identity, turned half round about the list's z at each cut: the matrices
// RT64 interpolates are the game's own, about the camera, and at a cut its test finds a camera that turned 180 degrees.
//
// The test is the one RT64_SKIP_CAMERA_CUTS makes (isCameraCut() in N64Recomp-browser's patches/rt64.patch): a camera
// that turned more than 45 degrees in one game frame, or whose eye jumped more than 8 near plane distances and more than
// 4 times its step the frame before, or that held still the frame before (its eye moved less than a twentieth of a near
// plane distance) and now turned more than 20 degrees or jumped more than 4. The game's near plane is a world unit away.
//
// func_8009989C sets a camera up for a frame (us.toml's hooks): the camera object it is given, or the one before where
// it is given none, which it keeps at 0x800CF2E0 either way, holds its view at +0xC, the translation at +0x10 and the
// rotation's rows at +0x1C, in world units, and the viewport's own display list at +0x8, which the frame's list calls
// before what the camera draws (its viewport, perspective normal and projection, then G_ENDDL), leaves room for three
// commands before the projection's Mtx at +0x48. Where the list's end is written, this puts gEXEnable and
// gEXSetViewMatrixFloat in its place, the end after them, and the matrix in a slot of view_slots_start that is the
// viewport's for good: RT64 reads it as it reads the list, and the game writes the viewport's Mtx beside it no sooner
// either.
//
// When it sets the viewport up the camera object already holds the next frame's view, so the view tested is the one
// read at the viewport's call before, the view the frame's models were drawn with. Tested a frame early, the cut came a
// frame before the models': the frames between the next two drew the world swept from the old shot's place to the new
// one's, the camera halfway between them as before. The first call for a viewport tests its own.

#include <cmath>
#include <cstdint>
#include <cstring>
#include <unordered_map>
#include <utility>

#include "recomp.h"

// A slot of 0x40 bytes a viewport, at the top of the extra RAM the patches are linked into (patches/patches.ld ends
// them below it), under 16 MB, where RT64 reads without its extended RDRAM.
static constexpr uint32_t view_slots_start = 0x80FFF000;
static constexpr uint32_t view_slots_end = 0x81000000;
static constexpr uint32_t view_slot_size = 0x40;
// RT64_SKIP_CAMERA_CUTS's limits (the header), the steps in near plane distances, which are world units here.
static constexpr float max_turn_cosine = 0.7071f;
static constexpr float min_jump = 8.0f;
static constexpr float min_jump_ratio = 4.0f;
static constexpr float max_still_step = 0.05f;
static constexpr float max_still_turn_cosine = 0.9397f;
static constexpr float min_still_jump = 4.0f;
// rt64_extended_gbi.h's gEXEnable for the extended opcode 0x64, and gEXSetViewMatrixFloat.
static constexpr uint32_t ex_enable_w0 = 0x00525464;
static constexpr uint32_t ex_enable_w1 = (1u << 28) | 0x64u;
static constexpr uint32_t ex_set_view_matrix_float_w0 = (0x64u << 24) | 0x2Eu;
static constexpr uint32_t g_enddl = 0xB8000000;

// A view as func_8009989C finds it in the camera object: rows r and translation t (row vectors, as RT64's matrices: a
// point p goes to p * r + t), in world units.
struct View {
    float r[3][3];
    float t[3];
};

// A viewport's slot; the view read at its call before (held), which this call tests; the view tested before (tested),
// how far its eye moved then (eye_step, -1 where not known), and whether the view handed to RT64 is turned.
struct Slot {
    uint32_t address;
    bool held = false;
    View view = {};
    bool tested = false;
    View last = {};
    float eye_step = -1.0f;
    bool turned = false;
};

static float load_f32(uint8_t* rdram, gpr addr) {
    int32_t bits = MEM_W(0, addr);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static void store_f32(uint8_t* rdram, gpr addr, float value) {
    int32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    MEM_W(0, addr) = bits;
}

// The inverse of r (rows: the camera's axes in the world) and the eye, where the view moves the origin from; false for
// a view that can't be inverted.
static bool camera_axes(const View& view, float (&inv)[3][3], float (&eye)[3]) {
    const float (&r)[3][3] = view.r;
    const float det = r[0][0] * (r[1][1] * r[2][2] - r[1][2] * r[2][1]) - r[0][1] * (r[1][0] * r[2][2] - r[1][2] * r[2][0]) +
        r[0][2] * (r[1][0] * r[2][1] - r[1][1] * r[2][0]);
    if (!std::isfinite(det) || std::fabs(det) < 1e-6f) {
        return false;
    }
    for (int i = 0; i < 3; i++) {
        for (int j = 0; j < 3; j++) {
            const int i1 = (i + 1) % 3, i2 = (i + 2) % 3, j1 = (j + 1) % 3, j2 = (j + 2) % 3;
            inv[j][i] = (r[i1][j1] * r[i2][j2] - r[i1][j2] * r[i2][j1]) / det;
        }
    }
    for (int j = 0; j < 3; j++) {
        eye[j] = -(view.t[0] * inv[0][j] + view.t[1] * inv[1][j] + view.t[2] * inv[2][j]);
    }
    return true;
}

// Whether the camera cut from prev to cur (the header), eye_step set to how far its eye moved, or -1 where that can't
// be read.
static bool is_camera_cut(const View& cur, const View& prev, float prev_eye_step, float& eye_step) {
    eye_step = -1.0f;
    float cur_inv[3][3], prev_inv[3][3], cur_eye[3], prev_eye[3];
    if (!camera_axes(cur, cur_inv, cur_eye) || !camera_axes(prev, prev_inv, prev_eye)) {
        return false;
    }
    const float dx = cur_eye[0] - prev_eye[0], dy = cur_eye[1] - prev_eye[1], dz = cur_eye[2] - prev_eye[2];
    const float step = std::sqrt(dx * dx + dy * dy + dz * dz);
    // The cosine of the turn, from its trace: the sum of each axis's cosine to its old place is 1 + 2 cos.
    float axis_cosines = 0.0f;
    for (int a = 0; a < 3; a++) {
        const float* c = cur_inv[a];
        const float* p = prev_inv[a];
        const float cl = std::sqrt(c[0] * c[0] + c[1] * c[1] + c[2] * c[2]);
        const float pl = std::sqrt(p[0] * p[0] + p[1] * p[1] + p[2] * p[2]);
        axis_cosines += (c[0] * p[0] + c[1] * p[1] + c[2] * p[2]) / (cl * pl);
    }
    const float turn_cosine = (axis_cosines - 1.0f) / 2.0f;
    if (!std::isfinite(step) || !std::isfinite(turn_cosine)) {
        return false;
    }
    eye_step = step;
    if (turn_cosine < max_turn_cosine || (step > min_jump && step > prev_eye_step * min_jump_ratio)) {
        return true;
    }
    const bool was_still = prev_eye_step >= 0.0f && prev_eye_step < max_still_step;
    return was_still && (turn_cosine < max_still_turn_cosine || step > min_still_jump);
}

// At func_8009989C's write of the viewport's G_ENDDL (end, its second word not yet written): returns where the end goes
// now, the list left as it was where there is no room or no slot.
extern "C" gpr r2_camera_view(uint8_t* rdram, gpr viewport, gpr end) {
    if (end + 0x18 > viewport + 0x48) {
        return end;
    }

    static std::unordered_map<uint32_t, Slot> slots;
    auto slot = slots.find((uint32_t)viewport);
    if (slot == slots.end()) {
        const uint32_t next = view_slots_start + (uint32_t)slots.size() * view_slot_size;
        if (next + view_slot_size > view_slots_end) {
            return end;
        }
        slot = slots.emplace((uint32_t)viewport, Slot{ next }).first;
    }

    const gpr camera = MEM_W(0, (gpr)(int32_t)0x800CF2E0);
    if ((uint32_t)camera < 0x80000000u || (uint32_t)camera >= 0x80800000u) {
        return end;
    }
    View view;
    for (int i = 0; i < 3; i++) {
        view.t[i] = load_f32(rdram, camera + 0x10 + i * 4);
        for (int j = 0; j < 3; j++) {
            view.r[i][j] = load_f32(rdram, camera + 0x1C + i * 0xC + j * 4);
        }
    }
    // The view this frame's models were drawn with is the one read at the call before: the camera object already
    // holds the next frame's view when the viewport is set up.
    Slot& s = slot->second;
    if (s.held) {
        std::swap(view, s.view);
    }
    else {
        s.view = view;
        s.held = true;
    }
    if (s.tested) {
        float eye_step;
        if (is_camera_cut(view, s.last, s.eye_step, eye_step)) {
            s.turned = !s.turned;
        }
        s.eye_step = eye_step;
    }
    s.last = view;
    s.tested = true;

    // The identity, or turned half round about z.
    const gpr matrix = (gpr)(int32_t)s.address;
    const float turn = s.turned ? -1.0f : 1.0f;
    for (int i = 0; i < 16; i++) {
        store_f32(rdram, matrix + i * 4, (i % 5 != 0) ? 0.0f : (i < 8 ? turn : 1.0f));
    }

    MEM_W(0x0, end) = (int32_t)ex_enable_w0;
    MEM_W(0x4, end) = (int32_t)ex_enable_w1;
    MEM_W(0x8, end) = (int32_t)ex_set_view_matrix_float_w0;
    MEM_W(0xC, end) = (int32_t)s.address;
    MEM_W(0x10, end) = (int32_t)g_enddl;
    return end + 0x10;
}
