#include "ui/chat.h"

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <deque>
#include <mutex>

#include "game/bridge.h"
#include "lang.h"
#include "log.h"
#include "settings.h"
#include "ui/chatwords.h"
#include "ui/dialog.h"
#include "ui/keyboard.h"
#include "ui/loading.h"
#include "ui/netstats.h"
#include "ui/overlay.h"
#include "ui/palette.h"
#include "ui/scoreboard.h"
#include "ui/text.h"
#include "ui/textfield.h"
#include "ui/theme.h"

namespace sampde::chat {
namespace {

using lang::Id;
using lang::tr;

constexpr int kMaxChars = 160;      // per line of script text
constexpr size_t kMaxInput = 128;   // SA-MP's limit for chat and commands
constexpr size_t kMaxHistory = 20;
constexpr size_t kMaxLines = 200;
constexpr int kWheelLines = 3;
constexpr float kLeft = 45, kTop = 10;            // where SA-MP has the lines, and the middle of the bar beside them
constexpr float kBarMiddle = 20;

struct Line {
    text::Rich segments;
    uint32_t rgb = 0xFFFFFF;           // colour of the whole line, for the script text
    wchar_t plain[kMaxChars] = {};     // without colour codes, for the script text
    double shown_at = 0;               // render thread: it fades in
    std::string time;                  // when it came, for /timestamp
    size_t rows = 0;                   // render thread: how many it takes on the screen, 0 = not known
};

std::mutex g_mutex;  // guards everything below: game thread writes, render thread draws
std::deque<Line> g_lines;
bool g_typing = false;
ui::TextField g_input(kMaxInput);
float g_input_alpha = 0;
float g_lines_alpha = 255;
int g_back = 0;  // how many lines the view is behind the newest one
View g_view;     // as last drawn
std::vector<std::string> g_names;
std::vector<std::wstring> g_history;
size_t g_history_at = 0;
std::vector<std::string> g_typed;

// Render thread only.
enum class Drag { none, bar, text } g_drag = Drag::none;
float g_grab = 0, g_wheel = 0;
struct Note {
    std::string text;
    ImVec2 at;
    double since = -10;
} g_note;
std::atomic<bool> g_has_mouse{false};

// Game thread only.
std::bitset<256> g_swallowed;  // keys whose press the game did not see: hide the release too
size_t g_opening = 0;          // the key that opened the input, while it is down

int lines_shown() { return settings::get(settings::Key::ChatLines); }

// --- input line (g_mutex held) ---

// What was typed when the input was closed without sending is still there, as in SA-MP.
void open_input() {
    g_typing = true;
    g_history_at = g_history.size();
}

void close_input() {
    g_typing = false;
    g_back = 0;
}

// Line 0 to 9 of the newest ten, null when there are not so many yet.
const Line* newest(size_t index) {
    index += g_lines.size() > kLines ? g_lines.size() - kLines : 0;
    return index < g_lines.size() ? &g_lines[index] : nullptr;
}

void recall(int step) {
    if (g_history.empty()) return;
    const auto at = static_cast<std::ptrdiff_t>(g_history_at) + step;
    if (at < 0) return;
    g_history_at = std::min(static_cast<size_t>(at), g_history.size());
    g_input.set(g_history_at < g_history.size() ? g_history[g_history_at] : std::wstring());
}

void submit() {
    close_input();
    const std::wstring typed = g_input.text();
    g_input.clear();
    if (typed.find_first_not_of(L' ') == std::wstring::npos) return;
    if (g_history.empty() || g_history.back() != typed) g_history.push_back(typed);
    if (g_history.size() > kMaxHistory) g_history.erase(g_history.begin());
    g_typed.push_back(text::to_server(text::utf8(typed)));
}

// PageUp and PageDown look through the lines that have gone by.
bool page_key(size_t key) {
    if (key != VK_PRIOR && key != VK_NEXT) return false;
    const int page = lines_shown();
    g_back = std::clamp(g_back + (key == VK_PRIOR ? page - 1 : 1 - page), 0, g_view.most);
    return true;
}

// ".ьь" is "/mm" on the same keys: a command does not need the other layout.
void type(wchar_t c) {
    const std::wstring before = g_input.before();
    const wchar_t key = chatwords::command_key(before, c);
    g_input.type(key ? key : c);
    if (key && before == L".") g_input.put(0, L'/');
}

// A key pressed while typing. Characters come as WM_CHAR after TranslateMessage.
void edit_key(const MSG& msg) {
    const bool ctrl = GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0;  // AltGr = Ctrl + Alt
    switch (msg.wParam) {
    case VK_RETURN: submit(); break;
    case VK_ESCAPE:
    case VK_F6: close_input(); break;
    case VK_UP: recall(-1); break;
    case VK_DOWN: recall(1); break;
    default:
        if (page_key(msg.wParam)) break;
        if (!g_input.key(static_cast<int>(msg.wParam), ctrl, GetKeyState(VK_SHIFT) < 0) && !ctrl) TranslateMessage(&msg);
        break;
    }
}

}  // namespace

namespace {

void put(uint32_t rgb, const std::string& message, text::Coding coding) {
    Line line;
    line.rgb = rgb & 0xFFFFFF;
    line.segments = text::parse(message, line.rgb, coding);
    std::string plain = text::strip_codes(message);
    for (char& c : plain) {
        if (c == '~' || static_cast<unsigned char>(c) < 32) c = ' ';  // '~' is markup for the game's text renderer
    }
    if (coding == text::Coding::Server) plain = text::utf8_from_server(plain);
    SLOG("chat: %s", plain.c_str());
    wcsncpy_s(line.plain, text::widen_utf8(plain.c_str()).c_str(), _TRUNCATE);
    SYSTEMTIME now;
    GetLocalTime(&now);
    char time[16];
    snprintf(time, sizeof(time), "[%02d:%02d:%02d] ", now.wHour, now.wMinute, now.wSecond);
    line.time = time;

    std::lock_guard<std::mutex> lock(g_mutex);
    g_lines.push_back(std::move(line));
    if (g_lines.size() > kMaxLines) g_lines.pop_front();
    if (g_back > 0) g_back = std::min(g_back + 1, static_cast<int>(g_lines.size()) - 1);  // the view stays
}

}  // namespace

void add(uint32_t rgb, const char* message) { put(rgb, message, text::Coding::Server); }

void say(const std::string& message, uint32_t rgb) { put(rgb, message, text::Coding::Utf8); }

void submit(const std::string& text) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_typed.push_back(text);
}

void open() {
    std::lock_guard<std::mutex> lock(g_mutex);
    open_input();
}

void take_typed(std::vector<std::string>& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    out.swap(g_typed);
    g_typed.clear();
}

bool typing() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_typing;
}

void set_names(std::vector<std::string> names) {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_names = std::move(names);
}

bool has_mouse() { return g_has_mouse; }

View view() {
    std::lock_guard<std::mutex> lock(g_mutex);
    return g_view;
}

bool handle_message(const MSG& msg) {
    const size_t key = msg.wParam & 0xFF;
    if (msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP) {
        const bool hide = g_swallowed.test(key);
        g_swallowed.reset(key);
        if (key == g_opening) g_opening = 0;
        return hide;
    }
    if (msg.message != WM_KEYDOWN && msg.message != WM_CHAR) return false;

    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_typing && !overlay::hud_visible()) close_input();
    if (msg.message == WM_CHAR) {
        if (!g_typing) return false;
        type(static_cast<wchar_t>(msg.wParam));
        return true;
    }
    const bool repeat = (msg.lParam & 0x40000000) != 0;
    if (g_typing) {
        // The key that opened the input is still down: it neither types nor closes it.
        if (!(repeat && (key == g_opening || key == VK_F6))) edit_key(msg);
        g_swallowed.set(key);
        return true;
    }
    if (overlay::active() && overlay::hud_visible() && loading::finished() && page_key(key)) {
        g_swallowed.set(key);
        return true;
    }
    if (repeat && g_swallowed.test(key)) return true;  // e.g. Enter held after sending
    if (!repeat && (key == 'T' || key == VK_F6) && overlay::hud_visible() && overlay::active() &&
        loading::finished()) {
        open_input();
        g_opening = key;
        g_swallowed.set(key);
        return true;
    }
    g_swallowed.reset(key);  // the game sees this press, so it must see the release
    return false;
}

namespace {

// How the lines are laid out now.
struct Layout {
    ImFont* font;
    float size, step, width;
    bool with_time;

    std::vector<text::Rich> rows_of(const Line& line) const {
        text::Rich whole;
        if (with_time) whole.push_back({0xFFFFFF, line.time});
        whole.insert(whole.end(), line.segments.begin(), line.segments.end());
        return text::wrap(font, size, whole, width);
    }
};

struct Row {
    text::Rich text;
    size_t line;  // which of g_lines
    float alpha, width;
};

bool inside(const ImVec2& p, const ImVec2& a, const ImVec2& b) { return p.x >= a.x && p.x < b.x && p.y >= a.y && p.y < b.y; }

// How far back the view can go: until the oldest lines fill it.
int most_back(const Layout& now, size_t page) {
    static Layout before = {};
    if (now.font != before.font || now.size != before.size || now.width != before.width || now.with_time != before.with_time) {
        before = now;
        for (Line& line : g_lines) line.rows = 0;
    }
    size_t rows = 0, fit = 0;
    for (Line& line : g_lines) {
        if (line.rows == 0) line.rows = now.rows_of(line).size();
        if ((rows += line.rows) > page) break;
        ++fit;
    }
    return static_cast<int>(g_lines.size() - std::max<size_t>(fit, std::min<size_t>(1, g_lines.size())));
}

// The bar at the left: its grip is dragged, a click beside the grip brings it there. True: the mouse is on it.
bool scroll_bar(const overlay::Frame& f, float height, int page, int most, bool live) {
    if (most <= 0 || (!g_typing && g_back <= 0)) return false;
    const float s = f.ui, top = std::round(kTop * s), way_all = static_cast<float>(page + most);
    const float grip = std::max(std::round(height * static_cast<float>(page) / way_all), 28 * s), way = std::max(height - grip, 1.0f);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool over = live && g_drag == Drag::none && inside(mouse, ImVec2(0, top - 4 * s), ImVec2((kLeft - 8) * s, top + height + 4 * s));
    float at = top + way * (1 - static_cast<float>(g_back) / static_cast<float>(most));
    if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        g_grab = mouse.y >= at && mouse.y < at + grip ? mouse.y - at : grip / 2;
        g_drag = Drag::bar;
    }
    const bool dragged = g_drag == Drag::bar;
    if (dragged) {
        at = std::clamp(mouse.y - g_grab, top, top + way);
        g_back = static_cast<int>(std::lround((1 - (at - top) / way) * static_cast<float>(most)));
    }
    const float alpha = g_typing ? g_input_alpha : 1.0f, middle = std::round(kBarMiddle * s), half = std::round((over || dragged ? 5 : 4) * s);
    f.draw->AddRectFilled(ImVec2(middle - half, top), ImVec2(middle + half, top + height), theme::fade(IM_COL32(0, 0, 0, 150), alpha), half);
    f.draw->AddRectFilled(ImVec2(middle - half, at), ImVec2(middle + half, at + grip),
                          theme::fade(theme::kWhite, alpha * (dragged ? 1.0f : over ? 0.85f : 0.65f)), half);
    return over || dragged;
}

// The line under the mouse and the name in it; a click copies one of them. `rows`: the lowest first. True: there is one.
bool line_under_mouse(const overlay::Frame& f, const Layout& l, const std::vector<Row>& rows) {
    const float s = f.ui, left = std::round(kLeft * s), top = std::round(kTop * s);
    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const auto y_of = [&](size_t i) { return top + l.step * static_cast<float>(rows.size() - 1 - i); };
    const float down = (mouse.y - top) / l.step;
    if (mouse.x < left - 5 * s || down < 0 || down >= static_cast<float>(rows.size())) return false;
    const size_t over = rows.size() - 1 - static_cast<size_t>(down), line = rows[over].line;
    std::string whole = text::plain(g_lines[line].segments);
    whole.erase(whole.find_last_not_of(' ') + 1);
    if (whole.empty() || mouse.x >= left + rows[over].width + 6 * s) return false;

    size_t lowest = over, highest = over;
    float widest = 0;
    for (size_t i = 0; i < rows.size(); ++i) {
        if (rows[i].line != line) continue;
        lowest = std::min(lowest, i);
        highest = std::max(highest, i);
        widest = std::max(widest, rows[i].width);
    }
    const ImVec2 a(left - 5 * s, y_of(highest)), b(left + widest + 6 * s, y_of(lowest) + l.step);
    f.draw->AddRectFilled(a, b, IM_COL32(0, 0, 0, 130), 4 * s);  // seen on a dark picture and on a bright one
    f.draw->AddRectFilled(a, b, theme::fade(theme::kWhite, 0.14f), 4 * s);

    const std::string row = text::plain(rows[over].text);
    const chatwords::Range name = chatwords::name_at(row, text::byte_at(l.font, l.size, row, mouse.x - left), g_names);
    if (!name.empty()) {
        const auto x_of = [&](size_t byte) { return left + l.font->CalcTextSizeA(l.size, FLT_MAX, 0.0f, row.c_str(), row.c_str() + byte).x; };
        f.draw->AddRectFilled(ImVec2(x_of(name.from) - 2 * s, y_of(over)), ImVec2(x_of(name.to) + 2 * s, y_of(over) + l.step),
                              theme::accent(), 3 * s);
    }
    if (ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        const std::string what = name.empty() ? whole : row.substr(name.from, name.to - name.from);
        if (ui::copy(text::widen_utf8(what.c_str())))
            g_note = {tr(name.empty() ? Id::chat_copied : Id::chat_name_copied), ImVec2(mouse.x + 14 * s, mouse.y + 16 * s), f.time};
    }
    return true;
}

// Says for a moment what the click did.
void draw_note(const overlay::Frame& f) {
    const float age = static_cast<float>(f.time - g_note.since), s = f.ui;
    const float alpha = std::min(theme::ease(age / 0.1f), 1 - std::clamp((age - 1.1f) / 0.25f, 0.0f, 1.0f));
    if (alpha <= 0) return;
    ImFont* font = f.font.chat;
    const float size = std::round(0.85f * font->FontSize), w = theme::width(font, size, g_note.text);
    const ImVec2 a(std::round(std::min(g_note.at.x, f.width - w - 24 * s)), std::round(g_note.at.y));
    const ImVec2 b(a.x + std::round(w + 20 * s), a.y + std::round(size + 12 * s));
    theme::panel(f.draw, a, b, 6 * s, s, alpha);
    f.draw->AddText(font, size, ImVec2(a.x + 10 * s, theme::top_of(font, size, (a.y + b.y) / 2)), theme::fade(theme::kWhite, alpha), g_note.text.c_str());
}

// The line that is typed. True: the mouse is on it.
bool draw_input(const overlay::Frame& f, float top, bool live) {
    g_input_alpha = theme::glide(g_input_alpha * 255, g_typing ? 255.0f : 0.0f, 26.0f, f.dt) / 255;
    if (g_input_alpha <= 0) return false;
    ImFont* font = f.font.chat;
    const float s = f.ui, size = font->FontSize, pad = std::round(12 * s);
    const ImVec2 a(std::round(kLeft * s) - pad, top);  // what is typed starts under the lines
    const float wide = std::min({800 * s, std::max(0.6f * f.width, 520 * s), f.width - 2 * a.x});  // SA-MP's
    const ImVec2 b(a.x + std::round(wide), a.y + std::round(size + 20 * s));
    theme::panel(f.draw, a, b, 6 * s, s, g_input_alpha);
    ui::TextField::Look look;
    look.font = font;
    look.size = size;
    look.colour = theme::fade(theme::kWhite, g_input_alpha);
    look.selection = theme::fade(theme::accent(), g_input_alpha);
    look.caret = g_typing ? theme::kWhite : 0;
    // At the end of the line what the keys type now: the layout, and Caps Lock in words.
    const bool caps = keyboard::caps();
    const std::string mark = keyboard::layout() + "  " + tr(caps ? Id::chat_caps_on : Id::chat_caps_off);
    const float small = std::round(0.78f * size), mark_x = std::round(b.x - pad - theme::width(font, small, mark));
    f.draw->AddText(font, small, ImVec2(mark_x, theme::top_of(font, small, (a.y + b.y) / 2)),
                    theme::fade(caps ? theme::accent_light() : theme::kGrey, g_input_alpha), mark.c_str());
    g_input.draw(f.draw, ImVec2(a.x + pad, a.y), ImVec2(mark_x - pad, b.y), look, f.time);

    const ImVec2 mouse = ImGui::GetIO().MousePos;
    const bool over = live && g_drag == Drag::none && inside(mouse, a, b);
    if (over && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
        if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) {
            g_input.key('A', true, false);
        } else {
            g_input.point(mouse.x, look, false);
            g_drag = Drag::text;
        }
    } else if (g_drag == Drag::text) {
        g_input.point(mouse.x, look, true);
    }
    return over || g_drag == Drag::text;
}

}  // namespace

void draw(const overlay::Frame& f) {
    const bool covered = scoreboard::is_open() || palette::is_open();
    std::lock_guard<std::mutex> lock(g_mutex);
    g_has_mouse = false;
    if (netstats::visible() && !g_typing) return;  // F5 held: the figures of the network in its place, as in SA-MP
    const ImGuiIO& io = ImGui::GetIO();
    const bool live = g_typing && !covered && ImGui::IsMousePosValid();
    if (!live || !ImGui::IsMouseDown(ImGuiMouseButton_Left)) g_drag = Drag::none;

    const float s = f.ui, left = std::round(kLeft * s), top = std::round(kTop * s), edge = std::max(1.0f, std::round(s));
    const size_t page = static_cast<size_t>(lines_shown());
    Layout l;
    l.font = f.font.chat;
    l.size = l.font->FontSize;
    l.step = std::round(l.size * 1.12f);
    l.width = f.width - left - 12 * s;
    l.with_time = settings::get(settings::Key::Timestamp) != 0;
    const float height = l.step * static_cast<float>(page);
    const int opacity = g_typing ? 100 : settings::get(settings::Key::ChatOpacity);
    g_lines_alpha = theme::glide(g_lines_alpha, 2.55f * static_cast<float>(opacity), 18.0f, f.dt);

    const int most = most_back(l, page);
    g_wheel = live ? g_wheel + io.MouseWheel * kWheelLines : 0;
    g_back = std::clamp(g_back + static_cast<int>(g_wheel), 0, most);
    g_wheel -= std::trunc(g_wheel);
    bool mouse = scroll_bar(f, height, static_cast<int>(page), most, live);

    // The newest lines that fit, long ones broken.
    std::vector<Row> rows;
    for (size_t i = g_lines.size() - static_cast<size_t>(g_back); i-- > 0 && rows.size() < page;) {
        Line& line = g_lines[i];
        if (line.shown_at == 0) line.shown_at = g_back > 0 ? f.time - 1 : f.time;  // only what is new fades in
        const float alpha = theme::ease(static_cast<float>((f.time - line.shown_at) / 0.18)) * g_lines_alpha / 255;
        std::vector<text::Rich> parts = l.rows_of(line);
        for (size_t p = parts.size(); p-- > 0 && rows.size() < page;) {
            const float width = text::width(l.font, l.size, parts[p]);
            rows.push_back({std::move(parts[p]), i, alpha, width});
        }
    }
    g_view = {left, top, l.step, static_cast<int>(rows.size()), static_cast<int>(page), g_back, most};
    if (live && !mouse && g_drag == Drag::none) mouse = line_under_mouse(f, l, rows);
    float y = top;
    for (size_t i = rows.size(); i-- > 0; y += l.step) text::draw(f.draw, l.font, l.size, ImVec2(left, y), rows[i].text, {edge, rows[i].alpha});

    mouse = draw_input(f, std::round(top + height + 8 * s), live) || mouse;
    g_has_mouse = mouse;
    draw_note(f);
}

const wchar_t* text_for_key(const char* key) {
    if (strncmp(key, "SAMPC", 5) != 0 || key[5] < '0' || key[5] > '9' || key[6] != '\0') return nullptr;
    if (overlay::active()) return L"";  // the overlay draws the chat itself
    static wchar_t shown[kLines][kMaxChars];
    const size_t index = static_cast<size_t>(key[5] - '0');
    std::lock_guard<std::mutex> lock(g_mutex);
    const Line* line = newest(index);
    wcscpy_s(shown[index], line ? line->plain : L"");
    return shown[index];
}

void sync_colours() {
    if (overlay::active()) return;
    std::lock_guard<std::mutex> lock(g_mutex);
    for (int i = 0; i < kLines; ++i) {
        const Line* line = newest(static_cast<size_t>(i));
        const uint32_t rgb = line ? line->rgb : 0xFFFFFF;
        bridge::set(bridge::kColourBase + 3 * i + 0, static_cast<int32_t>((rgb >> 16) & 0xFF));
        bridge::set(bridge::kColourBase + 3 * i + 1, static_cast<int32_t>((rgb >> 8) & 0xFF));
        bridge::set(bridge::kColourBase + 3 * i + 2, static_cast<int32_t>(rgb & 0xFF));
    }
}

}  // namespace sampde::chat
