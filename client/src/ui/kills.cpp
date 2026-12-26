#include "ui/kills.h"

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <cfloat>
#include <cmath>
#include <deque>
#include <map>
#include <mutex>

#include "log.h"
#include "ui/assets.h"
#include "ui/overlay.h"
#include "ui/text.h"
#include "ui/theme.h"

namespace sampde::kills {
namespace {

constexpr size_t kRows = 5;
constexpr const char* kLongestName = "LONGESTNICKNICK_NICKNICK";  // SA-MP keeps room for 24 letters
constexpr float kLeft = 0.75f, kTop = 0.3f;  // of the screen
constexpr float kPlate = 1.7f;               // the sign's side, by the size of the letters
constexpr float kNew = 0.25f;                // seconds a new row takes to appear

enum Reason { kRunOver = 49, kRotor = 50, kExplosion = 51, kFall = 54, kConnect = 200, kDisconnect = 201 };

struct Kill {
    std::string killer, victim;
    uint32_t killer_rgb = 0, victim_rgb = 0;
    int reason = 0;
    uint32_t number = 0;
};

std::mutex g_mutex;
std::deque<Kill> g_shared;  // under g_mutex, the newest at the end
uint32_t g_number = 0;      // under g_mutex
std::atomic<bool> g_on{true};

// Render thread.
struct Appeared {
    uint32_t number = 0;
    float part = 0;
};
struct Picture {
    overlay::Texture texture;  // without a view: this game has no such picture
    int side = 0;
};
std::map<std::string, Picture> g_pictures;
Appeared g_appeared[kRows];

const char* weapon_picture(int weapon) {
    static constexpr const char* kNames[] = {
        "FIST", "BRASS_KNUCKLES", "GOLFCLUB", "NIGHTSTICK", "KNIFE", "BASEBALL_BAT", "SHOVEL", "POOLCUE", "KATANA", "CHAINSAW",
        "DILDO1", "DILDO1", "DILDO3", "DILDO4", "FLOWERS", "CANE", "HAND_GRENADE", "TEARGAS", "MOLOTOV", nullptr,
        nullptr, nullptr, "SEMI_AUTO_COLT_45", "SILENCED_PISTOL", "DESERT_EAGLE", "CHROMEGUN", "SAWN_OFF_SHOTGUN", "PUMPSHOTGUN",
        "UZI", "MP5", "AK47", "COLT_M4_SCOPE", "TEC9", "COUNTRYSIDE_RIFLE", "SNIPER_RIFLE", "RPG", "HEATSEEKER", "FLAMETHROWER",
        "MINIGUN", "SATCHEL", "REMOTE_BOMB", "SPRAYCAN", "FIRE_EXTINGUISHER", "CAMERA", "NIGHTVISION", "IRVISION", "PARACHUTE"};
    return weapon >= 0 && weapon < static_cast<int>(std::size(kNames)) ? kNames[weapon] : nullptr;
}

std::string picture_of(int reason) {
    switch (reason) {
    case kRunOver: return "SanAndreas/UI/Textures/Buttons/VGD/T_icon_vehicle_enter_BC";
    case kRotor: return "SanAndreas/UI/Textures/Buttons/VGD/T_hud_chopper_BC";
    default: break;
    }
    const char* weapon = weapon_picture(reason);
    return weapon ? std::string("SanAndreas/UI/Textures/Weapons/T_") + weapon + "_BC" : std::string();
}

// The picture as a white mask of so many pixels, which lies on the black plate. It is averaged as light, or the many thin
// lines of the weapons go grey, and only what is seen counts: the buttons' signs are small in a ring on a grey disc.
txd::Image mask_of(const txd::Image& image, int side) {
    constexpr float kRing = 0.86f, kDisc = 80.0f / 255;
    const bool button = image.name.compare(0, 6, "T_hud_") == 0 || image.name.compare(0, 7, "T_icon_") == 0;
    std::vector<float> light(static_cast<size_t>(image.width) * static_cast<size_t>(image.height));
    int left = image.width, top = image.height, right = -1, bottom = -1;
    const float middle = static_cast<float>(image.width) / 2;
    for (int y = 0; y < image.height; ++y)
        for (int x = 0; x < image.width; ++x) {
            const uint8_t* p = &image.data[static_cast<size_t>(y) * image.pitch + static_cast<size_t>(x) * 4];
            float seen = static_cast<float>(p[3]) / 255;
            if (button) {
                const float r = std::hypot(static_cast<float>(x) + 0.5f - middle, static_cast<float>(y) + 0.5f - middle) / middle;
                seen = r > kRing ? 0 : std::max(0.0f, (seen - kDisc) / (1 - kDisc));
            }
            const float value = seen * std::pow(static_cast<float>(p[1]) / 255, 2.2f);
            light[static_cast<size_t>(y) * static_cast<size_t>(image.width) + static_cast<size_t>(x)] = value;
            if (value < 0.05f) continue;
            left = std::min(left, x), right = std::max(right, x);
            top = std::min(top, y), bottom = std::max(bottom, y);
        }
    txd::Image out;
    if (right < left || side < 1) return out;
    out.name = image.name;
    out.width = out.height = side;
    out.pitch = static_cast<uint32_t>(side) * 4;
    out.data.assign(static_cast<size_t>(out.pitch) * static_cast<size_t>(side), 255);
    const float whole = static_cast<float>(std::max(right - left, bottom - top) + 1), step = whole / static_cast<float>(side);
    const float from_x = static_cast<float>(left + right + 1) / 2 - whole / 2, from_y = static_cast<float>(top + bottom + 1) / 2 - whole / 2;
    for (int y = 0; y < side; ++y)
        for (int x = 0; x < side; ++x) {
            const float x0 = from_x + static_cast<float>(x) * step, y0 = from_y + static_cast<float>(y) * step;
            float sum = 0;
            for (int v = std::max(0, static_cast<int>(y0)); v < image.height && static_cast<float>(v) < y0 + step; ++v)
                for (int u = std::max(0, static_cast<int>(x0)); u < image.width && static_cast<float>(u) < x0 + step; ++u) {
                    const float w = std::min(static_cast<float>(u + 1), x0 + step) - std::max(static_cast<float>(u), x0);
                    const float h = std::min(static_cast<float>(v + 1), y0 + step) - std::max(static_cast<float>(v), y0);
                    if (w > 0 && h > 0) sum += w * h * light[static_cast<size_t>(v) * static_cast<size_t>(image.width) + static_cast<size_t>(u)];
                }
            const float value = std::pow(std::min(1.0f, sum / (step * step)), 1 / 2.2f);
            out.data[static_cast<size_t>(y) * out.pitch + static_cast<size_t>(x) * 4 + 3] = static_cast<uint8_t>(std::lround(255 * value));
        }
    return out;
}

ID3D11ShaderResourceView* picture(int reason, int side) {
    const std::string path = picture_of(reason);
    if (path.empty()) return nullptr;
    Picture& known = g_pictures[path];
    if (known.side == side) return known.texture.view;
    overlay::free_texture(known.texture);  // the letters have another size now
    known.side = side;
    txd::Image image;
    if (assets::picture(path, image) && txd::to_bgra(image)) image = mask_of(image, side);
    else image = {};
    if (!image.data.empty()) known.texture = overlay::create_texture(image);
    if (!known.texture.view) SLOG("kills: no picture %s", path.c_str());
    return known.texture.view;
}

// Signs this game has no picture of. All in a square with the side 1.
struct Pen {
    ImDrawList* list;
    ImVec2 at;
    float side;
    ImU32 colour;
    ImVec2 p(float x, float y) const { return ImVec2(at.x + x * side, at.y + y * side); }
    void dot(float x, float y, float r, ImU32 c) const { list->AddCircleFilled(p(x, y), r * side, c, 24); }
    void stroke(float x0, float y0, float x1, float y1, float thick) const {
        list->AddLine(p(x0, y0), p(x1, y1), colour, thick * side);
        dot(x0, y0, thick / 2, colour);
        dot(x1, y1, thick / 2, colour);
    }
};

void draw_blast(const Pen& pen) {  // the star of an explosion
    ImVec2 points[16];
    for (int i = 0; i < 16; ++i) {
        const float angle = static_cast<float>(i) * 3.14159265f / 8, r = i % 2 ? 0.2f : i % 4 ? 0.36f : 0.46f;
        points[i] = pen.p(0.5f + r * std::sin(angle), 0.5f - r * std::cos(angle));
    }
    pen.list->AddConcavePolyFilled(points, 16, pen.colour);
}

void draw_computer(const Pen& pen) {
    // SA-MP's join/leave symbol: a monitor with a short stand on the black plate.
    pen.list->AddRectFilled(pen.p(0.25f, 0.23f), pen.p(0.75f, 0.66f), pen.colour, 0.035f * pen.side);
    pen.list->AddRectFilled(pen.p(0.45f, 0.66f), pen.p(0.55f, 0.76f), pen.colour);
    pen.list->AddRectFilled(pen.p(0.31f, 0.76f), pen.p(0.69f, 0.82f), pen.colour, 0.02f * pen.side);
}

void draw_fall(const Pen& pen) {  // somebody falls on the back, arms and legs up
    pen.dot(0.24f, 0.5f, 0.105f, pen.colour);
    pen.stroke(0.37f, 0.62f, 0.58f, 0.74f, 0.17f);
    pen.stroke(0.38f, 0.58f, 0.42f, 0.36f, 0.09f);
    pen.stroke(0.42f, 0.36f, 0.34f, 0.17f, 0.09f);
    pen.stroke(0.6f, 0.72f, 0.72f, 0.5f, 0.105f);
    pen.stroke(0.72f, 0.5f, 0.66f, 0.26f, 0.105f);
    pen.stroke(0.62f, 0.75f, 0.84f, 0.64f, 0.105f);
    pen.stroke(0.84f, 0.64f, 0.87f, 0.4f, 0.105f);
}

void draw_skull(const Pen& pen, ImU32 dark) {
    pen.stroke(0.15f, 0.66f, 0.85f, 0.92f, 0.09f);
    pen.stroke(0.15f, 0.92f, 0.85f, 0.66f, 0.09f);
    for (const float x : {0.13f, 0.87f})
        for (const float y : {0.63f, 0.95f}) pen.dot(x, y, 0.05f, pen.colour);
    pen.dot(0.5f, 0.4f, 0.325f, dark);  // a dark edge between the bones and the skull
    pen.list->AddRectFilled(pen.p(0.33f, 0.5f), pen.p(0.67f, 0.81f), dark, 0.09f * pen.side);
    pen.dot(0.5f, 0.38f, 0.285f, pen.colour);
    pen.list->AddRectFilled(pen.p(0.36f, 0.52f), pen.p(0.64f, 0.77f), pen.colour, 0.06f * pen.side);
    pen.dot(0.385f, 0.42f, 0.085f, dark);
    pen.dot(0.615f, 0.42f, 0.085f, dark);
    pen.list->AddTriangleFilled(pen.p(0.5f, 0.5f), pen.p(0.55f, 0.59f), pen.p(0.45f, 0.59f), dark);
    for (const float x : {0.455f, 0.545f}) pen.list->AddLine(pen.p(x, 0.66f), pen.p(x, 0.77f), dark, std::max(1.0f, 0.025f * pen.side));
}

void draw_sign(ImDrawList* list, const ImVec2& at, float side, int reason, float alpha, float scale) {
    const ImU32 plate = IM_COL32(0, 0, 0, static_cast<int>(255 * alpha));
    list->AddRectFilled(at, ImVec2(at.x + side, at.y + side), plate, std::round(5 * scale));
    // SA-MP's blue and red of those who come and go, lighter: they have to be seen on the black.
    const ImU32 colour = theme::fade(reason == kConnect ? IM_COL32(110, 150, 255, 255) : reason == kDisconnect ? IM_COL32(255, 92, 92, 255) : theme::kWhite, alpha);
    const float edge = std::round(side * 0.09f);
    if (ID3D11ShaderResourceView* view = picture(reason, static_cast<int>(side - 2 * edge))) {
        list->AddImage(reinterpret_cast<ImTextureID>(view), ImVec2(at.x + edge, at.y + edge), ImVec2(at.x + side - edge, at.y + side - edge),
                       ImVec2(0, 0), ImVec2(1, 1), colour);
        return;
    }
    const Pen pen{list, at, side, colour};
    if (reason == kConnect || reason == kDisconnect) draw_computer(pen);
    else if (reason == kExplosion) draw_blast(pen);
    else if (reason == kFall) draw_fall(pen);
    else draw_skull(pen, plate);
}

}  // namespace

void add(const std::string& killer, uint32_t killer_rgb, const std::string& victim, uint32_t victim_rgb, int reason) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_shared.push_back({killer, victim, killer_rgb, victim_rgb, reason, ++g_number});
    if (g_shared.size() > kRows) g_shared.pop_front();
}

void clear() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_shared.clear();
}

void toggle() { g_on = !g_on; }

void draw(const overlay::Frame& f) {
    static std::deque<Kill> rows;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        rows = g_shared;
    }
    if (!g_on || rows.empty()) return;
    ImFont* const font = f.font.chat;
    const float size = font->FontSize, side = std::round(size * kPlate), gap = std::round(5 * f.ui);
    const float longest = std::ceil(font->CalcTextSizeA(size, FLT_MAX, 0, kLongestName).x);
    const float margin = std::round(8 * f.ui);
    const float left = std::round(std::min(kLeft * f.width, f.width - margin - side - 2 * gap - 2 * longest));
    const float sign_x = left + longest + gap;
    text::Paint paint;
    paint.edge = std::max(1.0f, std::round(f.ui));
    for (size_t i = 0; i < rows.size(); ++i) {
        const Kill& k = rows[i];
        if (k.victim.empty()) continue;  // servers clear the list with players who are not there
        // SA-MP's rows stand from the top and move up when the list is full.
        const float y = std::round(kTop * f.height) + static_cast<float>(i) * (side + gap);
        Appeared& a = g_appeared[k.number % kRows];
        if (a.number != k.number) a = {k.number, 0};
        a.part = std::min(1.0f, a.part + f.dt / kNew);
        paint.alpha = theme::ease(a.part);
        const float top = theme::top_of(font, size, y + side / 2);
        const auto name = [&](const std::string& who, uint32_t rgb, bool right_of_it) {
            const text::Rich rich = {{rgb, text::utf8_from_server(who)}};
            const float x = right_of_it ? sign_x + side + gap : sign_x - gap - text::width(font, size, rich);
            text::draw(f.draw, font, size, ImVec2(std::round(x), top), rich, paint);
        };
        // Whom nobody has killed stands where the killer would, before the sign.
        if (k.killer.empty()) {
            name(k.victim, k.victim_rgb, false);
        } else {
            name(k.killer, k.killer_rgb, false);
            name(k.victim, k.victim_rgb, true);
        }
        draw_sign(f.draw, ImVec2(sign_x, y), side, k.reason, paint.alpha, f.ui);
    }
}

}  // namespace sampde::kills
