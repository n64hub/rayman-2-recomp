// Mouse look: the General tab's Mouse Sensitivity (config.cpp) turns the game's camera by the mouse, 0 leaving it to
// the stick and the C buttons as the console does. The game reads no mouse, so the camera is turned where it is kept:
// the camera's superobject (its pointer at 0x800E5FF8) and its matrix, which the game reads back each frame
// (docs/architecture.md, The camera). main.cpp's poll_input adds each poll's motion (RecompFrontend's deltas, scaled by
// the option) to what this holds, and us.toml's hook at the end of func_8008E944, as each frame starts, turns the
// camera by it on the game's own thread.
//
// Mouse x turns the view: behind Rayman the camera swings around him as a C-Left or C-Right press does, about the point
// it follows (his place), and the game swings it back behind him as it does after one; in first person (C-Up), once the
// camera is at his head, it turns in place. Mouse y looks up and down in first person only, the way the game's stick does
// there: pulled back (the mouse moved toward the player) looks up. Only the camera that follows Rayman and first
// person's, by the camera's mode: not a cutscene's, the Hall of Doors' or a menu's, which the game places itself each
// frame, so a turn drew them turned for a frame. And only while a level plays (mode 9 at 0x800E5D43), half a second
// after it starts, with no pause menu (0x800C87D0): motion meanwhile is dropped.

#include <algorithm>
#include <cmath>
#include <cstring>
#include <mutex>

#include "recomp.h"
#include "recompinput/recompinput.h"
#include "rayman2.h"

// Radians the view turns for a pixel of motion at 100%.
static constexpr float radians_per_pixel = 0.004f;
// The cineinfo's eight last points the camera follows (Rayman's place, oldest first from +0xD8, 12 bytes each): the
// newest one's x.
static constexpr uint32_t followed_x = 0xD8 + 7 * 12;
// The camera's distance across the ground from the point it follows (behind Rayman about 7-8), past which it follows
// nothing mouse look should turn about.
static constexpr float follow_distance_limit = 30.0f;
// In first person the camera is at Rayman's head (about 0.1 from the point it follows): farther, the game is still moving
// it there from behind him, and places it itself each frame.
static constexpr float first_person_distance = 0.5f;
// Frames a level plays before its camera is turned (half a second).
static constexpr int settle_frames = 30;
// How far first person looks up or down, about as far as the stick reaches (column 2's z about 0.95).
static constexpr float pitch_limit = 1.25f;

static std::mutex motion_mutex;
static float motion_x = 0.0f;
static float motion_y = 0.0f;

extern "C" void r2_add_mouse_motion(float x, float y) {
    std::lock_guard lock{ motion_mutex };
    motion_x += x;
    motion_y += y;
}

extern "C" void r2_poll_mouse() {
    float x, y;
    recompinput::get_mouse_deltas(&x, &y);
    if (x != 0.0f || y != 0.0f) {
        r2_add_mouse_motion(x, y);
    }
}

static bool in_rdram(uint32_t addr) {
    return addr >= 0x80000000u && addr < 0x80800000u && (addr & 3) == 0;
}

static float load_f32(uint8_t* rdram, uint32_t addr) {
    int32_t bits = MEM_W(0, (gpr)(int32_t)addr);
    float value;
    std::memcpy(&value, &bits, sizeof(value));
    return value;
}

static void store_f32(uint8_t* rdram, uint32_t addr, float value) {
    int32_t bits;
    std::memcpy(&bits, &value, sizeof(bits));
    MEM_W(0, (gpr)(int32_t)addr) = bits;
}

// Rotates the x and y of the three floats at addr about the vertical (z), by c and s.
static void turn_xy(uint8_t* rdram, uint32_t addr, float c, float s) {
    float x = load_f32(rdram, addr), y = load_f32(rdram, addr + 4);
    store_f32(rdram, addr, c * x - s * y);
    store_f32(rdram, addr + 4, s * x + c * y);
}

extern "C" void r2_mouse_look(uint8_t* rdram) {
    float x, y;
    {
        std::lock_guard lock{ motion_mutex };
        x = motion_x;
        y = motion_y;
        motion_x = motion_y = 0.0f;
    }
    // A level's camera is its own once the level has played a moment: in its first frames the camera is still the one
    // it starts with, before a cutscene's or the Hall of Doors' takes it over.
    uint32_t spo = MEM_W(0, (gpr)(int32_t)0x800E5FF8);
    static uint32_t settled_spo = 0;
    static int settled_frames = 0;
    if (MEM_BU(0, (gpr)(int32_t)0x800E5D43) != 9 || spo != settled_spo) {
        settled_spo = spo;
        settled_frames = 0;
    }
    else if (settled_frames < settle_frames) {
        settled_frames++;
    }
    if ((x == 0.0f && y == 0.0f) || settled_frames < settle_frames || MEM_BU(0, (gpr)(int32_t)0x800C87D0) != 0) {
        return;
    }

    // The superobject's engine object (+0x4) holds its cineinfo (+0x10); its matrix (+0x20) the camera's position
    // (+0x4) and three columns (+0x10, +0x1C, +0x28): the first is level, the side, and the other two turn about it as
    // the view looks up and down.
    if (!in_rdram(spo)) return;
    uint32_t engine = MEM_W(0x4, (gpr)(int32_t)spo);
    uint32_t matrix = MEM_W(0x20, (gpr)(int32_t)spo);
    if (!in_rdram(engine) || !in_rdram(matrix)) return;
    uint32_t cine = MEM_W(0x10, (gpr)(int32_t)engine);
    if (!in_rdram(cine)) return;
    // The camera's mode, at the cineinfo's +0xC, and its byte +0x73: 0x80 clear where the camera follows Rayman; set in
    // first person, with 0x02 (0xAB), and in a cutscene, the Hall of Doors and the menus, without it (0x8D, 0x89, 0x88,
    // 0xA5, 0x80), whose cameras the game places itself each frame.
    uint32_t camera_mode = MEM_W(0xC, (gpr)(int32_t)cine);
    if (!in_rdram(camera_mode)) return;
    uint8_t mode_flags = MEM_BU(0x73, (gpr)(int32_t)camera_mode);
    bool first_person = (mode_flags & 0x80) != 0;
    if (first_person && (mode_flags & 0x02) == 0) return;
    if (std::fabs(load_f32(rdram, matrix + 0x18)) > 0.2f) return;

    // The point the camera follows, the newest of the eight it keeps: turned about it, the camera keeps its distance from
    // Rayman wherever he has gone.
    float pivot_x = load_f32(rdram, cine + followed_x), pivot_y = load_f32(rdram, cine + followed_x + 4);
    float dx = load_f32(rdram, matrix + 0x4) - pivot_x, dy = load_f32(rdram, matrix + 0x8) - pivot_y;
    float limit = first_person ? first_person_distance : follow_distance_limit;
    if (!std::isfinite(dx + dy) || dx * dx + dy * dy > limit * limit) return;

    // A positive angle turns counterclockwise seen from above, the way C-Right swings the camera, so the view left.
    float yaw = -x * radians_per_pixel;
    if (yaw != 0.0f) {
        float c = std::cos(yaw), s = std::sin(yaw);
        if (!first_person) {
            store_f32(rdram, matrix + 0x4, pivot_x + c * dx - s * dy);
            store_f32(rdram, matrix + 0x8, pivot_y + s * dx + c * dy);
        }
        turn_xy(rdram, matrix + 0x10, c, s);
        turn_xy(rdram, matrix + 0x1C, c, s);
        turn_xy(rdram, matrix + 0x28, c, s);
    }

    // Column 2 is the view's back, column 3 its up: a positive angle tips the back up, so the view looks down. The game
    // doesn't hold the view to its own limits once it is turned, so the mouse stops at pitch_limit (or where the stick
    // left it, past that).
    if (first_person && y != 0.0f) {
        float b[3], u[3];
        for (int i = 0; i < 3; i++) {
            b[i] = load_f32(rdram, matrix + 0x1C + i * 4);
            u[i] = load_f32(rdram, matrix + 0x28 + i * 4);
        }
        float pitch = std::atan2(b[2], u[2]);
        float reach = std::max(pitch_limit, std::fabs(pitch));
        float angle = std::clamp(pitch - y * radians_per_pixel, -reach, reach) - pitch;
        float c = std::cos(angle), s = std::sin(angle);
        for (int i = 0; i < 3; i++) {
            store_f32(rdram, matrix + 0x1C + i * 4, c * b[i] + s * u[i]);
            store_f32(rdram, matrix + 0x28 + i * 4, -s * b[i] + c * u[i]);
        }
    }
}
