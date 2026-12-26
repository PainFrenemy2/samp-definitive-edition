#include "ui/dialog.h"

#include <imgui.h>

#include <algorithm>
#include <atomic>
#include <bitset>
#include <cfloat>
#include <cmath>
#include <deque>
#include <mutex>
#include <utility>

#include "log.h"
#include "ui/chat.h"
#include "ui/keyboard.h"
#include "ui/overlay.h"
#include "ui/text.h"
#include "ui/textfield.h"
#include "ui/theme.h"

namespace sampde::dialog {
namespace {

// SA-MP's, where the server gives none: of the text, the items of lists and the caption.
constexpr uint32_t kTextColour = 0xA9C4E4, kItemColour = 0xFFFFFF, kTitleColour = 0xD2D2D2;
constexpr size_t kMaxInput = 128;
constexpr double kOpenTime = 0.14;
constexpr double kHoldTime = 0.10, kCloseTime = 0.09;  // an answered one waits for the next: servers have menus of them
constexpr ULONGLONG kPointerStaysMs = 250;

struct Cell {
    text::Rich rich;    // UTF-8 segments
    std::string plain;  // CP1251 without colour codes, for the response
};
using Row = std::vector<Cell>;

struct Dialog {
    int id = 0;
    int style = 0;
    text::Rich title;
    std::string button1, button2;  // UTF-8
    std::vector<Row> rows;         // body lines split at tabs; for kTabListHeaders the first is the header
    int selected = 0;
};

struct Key {
    int code = 0;      // virtual key, or a UTF-16 unit when typed
    bool typed = false;
    bool repeat = false, ctrl = false, shift = false;
};

// Game thread -> render thread, guarded by g_mutex.
std::mutex g_mutex;
Dialog g_pending;
bool g_have_pending = false;
bool g_hide_pending = false;
std::deque<Key> g_keys;
std::vector<Response> g_responses;
std::atomic<bool> g_open{false};
std::atomic<int> g_id{-1};
std::atomic<int> g_selected_now{0};
std::atomic<ULONGLONG> g_answered_at{0};

// Game thread only.
std::bitset<256> g_swallowed;

// Render thread only.
enum class State { Closed, Open, Closing };
State g_state = State::Closed;
double g_since = 0;        // when the state began
Dialog g_dialog;
ui::TextField g_input(kMaxInput);
int g_selected = 0;
int g_answer = -1;         // the button that closed it
float g_scroll = 0, g_scroll_to = 0;  // pixels
float g_mark = 0;                     // where the highlight is on its way to the selected row, pixels
bool g_jump = false;                  // the first frame: everything starts where it belongs
bool g_drag_bar = false, g_drag_text = false;
float g_grab = 0;

// The sizes of the dialog on this screen, made when one opens or the picture changes. What is as wide as what, the
// tab stops and columns, are SA-MP's (samp.dll 0.3.7), in pixels of its 18-pixel text times k: servers lay out their
// texts and tables by them. The room around them is ours, roomier than SA-MP's.
struct Layout {
    float width = 0, height = 0, ui = 0;  // of the frame it was made for
    std::vector<Row> rows;                // what is shown, the header first: long lines of a message are broken
    std::vector<std::vector<float>> offsets;  // of each cell of each row, from text_x
    ImFont* font = nullptr;               // of the rows
    float text = 0;                       // its size
    float k = 1;
    float w = 0, h = 0, cap = 0;          // the dialog, its caption
    float box_x = 0, box_y = 0, box_h = 0;  // the list box, or the text of a message, from the dialog's corner
    float inset = 0;                      // from the box's top to its first row
    float text_x = 0;                     // of the rows, from the dialog's left
    float header_y = 0, header_h = 0;     // of a tab list's header
    float field_y = 0, field_h = 0;       // of an input
    float button_y = 0, button_w = 0, button_h = 0, button_gap = 0;
    float row = 0, view = 0, all = 0;     // pitch of the rows, the part of them in sight, all of them
};
Layout g_layout;
ImFont* g_chat_font = nullptr;

// Our room, in pixels of the 18-pixel text.
constexpr float kCaption = 40, kTitleIn = 16;
constexpr float kTextIn = 24, kTextGap = 16, kLinePitch = 25;  // a message
constexpr float kBoxIn = 12, kRowPitch = 28, kRowIn = 14, kRowsInSight = 15, kHeader = 30;  // a list
constexpr float kFieldGap = 14, kField = 42;
constexpr float kButtonsGap = 18, kButtonH = 38, kButtonW = 120, kButtonPad = 30, kButtonApart = 16, kBottom = 16;

bool is_list(int style) { return style == kList || style == kTabList || style == kTabListHeaders; }
bool is_input(int style) { return style == kInput || style == kPassword; }
bool has_header() { return g_dialog.style == kTabListHeaders && !g_dialog.rows.empty(); }
int items() { return static_cast<int>(g_dialog.rows.size()) - (has_header() ? 1 : 0); }

void respond(int button, double now) {
    Response r;
    r.id = g_dialog.id;
    r.button = button;
    if (is_list(g_dialog.style)) {
        r.list_item = g_selected;
        const size_t row = static_cast<size_t>(g_selected) + (has_header() ? 1 : 0);
        if (row < g_dialog.rows.size() && !g_dialog.rows[row].empty()) {
            // A tab list answers with its first column, a plain list with the whole line.
            const Row& cells = g_dialog.rows[row];
            const size_t count = g_dialog.style == kList ? cells.size() : 1;
            for (size_t c = 0; c < count; ++c) r.text += (c ? "\t" : "") + cells[c].plain;
        }
    } else if (is_input(g_dialog.style)) {
        r.text = text::to_server(text::utf8(g_input.text()));
    }
    const bool cyrillic = is_input(g_dialog.style) &&
                          std::any_of(g_input.text().begin(), g_input.text().end(), [](wchar_t c) { return c >= 0x400 && c < 0x530; });
    SLOG("dialog: %d answered with button %d, item %d%s", r.id, r.button, r.list_item, cyrillic ? ", in Cyrillic" : "");
    g_answered_at = GetTickCount64();
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        g_responses.push_back(std::move(r));
        if (!g_have_pending) g_open = false;
    }
    g_state = State::Closing;
    g_since = now;
    g_answer = button;
}

// DrawText's DT_EXPANDTABS: a stop every 8 average letters of the font, which Arial Bold has 0.42 of its height wide.
float tab_stop(float size) { return 8 * std::max(1.0f, std::floor(0.42f * size)); }

// The cells of a line at the tab stops, from the start of the line.
std::vector<float> at_tab_stops(const Row& row, ImFont* font, float size) {
    std::vector<float> xs;
    const float tab = tab_stop(size);
    float x = 0;
    for (size_t c = 0; c < row.size(); ++c) {
        if (c > 0) x = (std::floor(x / tab) + 1) * tab;
        xs.push_back(x);
        x += text::width(font, size, row[c].rich);
    }
    return xs;
}

float line_width(const Row& row, const std::vector<float>& xs, ImFont* font, float size) {
    return row.empty() ? 0 : xs.back() + text::width(font, size, row.back().rich);
}

// The columns of a tab list: each as wide as its widest cell and a gap; a narrow table spreads its columns over the
// least width, as SA-MP's does.
float columns_of(Layout& l, float row_size, std::vector<float>& columns) {
    const float k = l.k;
    const bool header = has_header();
    columns.clear();
    for (size_t r = 0; r < l.rows.size(); ++r) {
        const bool head = header && r == 0;
        for (size_t c = 0; c < l.rows[r].size(); ++c) {
            if (columns.size() <= c) columns.push_back(0);
            const float w = head ? text::width(g_chat_font, g_chat_font->FontSize, l.rows[r][c].rich)
                                 : text::width(l.font, row_size, l.rows[r][c].rich);
            columns[c] = std::max(columns[c], std::ceil(w));
        }
    }
    float total = 0;
    for (float& c : columns) total += (c += std::round(24 * k));
    const float sides = 2 * l.text_x, least = std::round(440 * k);
    const float w = std::max(total + sides, least);
    if (columns.size() > 1 && total + sides < w) {
        const float more = std::floor((w - sides - total) / static_cast<float>(columns.size() - 1));
        for (size_t c = 0; c + 1 < columns.size(); ++c) columns[c] += more;
    }
    return std::round(w);
}

void lay_out(const overlay::Frame& f) {
    Layout& l = g_layout;
    l = Layout();
    l.width = f.width;
    l.height = f.height;
    l.ui = f.ui;
    g_chat_font = f.font.chat;
    // The letters of SA-MP's dialogs are those of its chat, 18 pixels at 1080 lines: everything is measured by them.
    const float k = l.k = f.font.chat->FontSize / 18.0f;
    auto px = [k](float v) { return std::round(v * k); };
    const bool list = is_list(g_dialog.style), table = g_dialog.style == kTabList || g_dialog.style == kTabListHeaders;
    const bool input = is_input(g_dialog.style), header = has_header();
    const float most = std::floor(f.width * 0.94f);  // SA-MP's may leave the screen; ours stay on it
    l.cap = px(kCaption);
    l.button_w = px(kButtonW);
    for (const std::string* label : {&g_dialog.button1, &g_dialog.button2})
        l.button_w = std::max(l.button_w, std::ceil(theme::width(f.font.chat, f.font.chat->FontSize, *label)) + px(kButtonPad));
    l.button_h = px(kButtonH);
    l.button_gap = px(kButtonApart);
    const float buttons = 2 * l.button_w + l.button_gap + 2 * px(kBoxIn + kRowIn);

    if (list) {
        // Rows in SA-MP's 20-pixel font, in a box under the caption.
        l.font = f.font.list ? f.font.list : f.font.chat;
        l.text = l.font->FontSize;
        l.row = px(kRowPitch);
        l.box_x = px(kBoxIn);
        l.text_x = px(kBoxIn + kRowIn);
        l.rows = g_dialog.rows;
        float w = 0;
        if (table) {
            std::vector<float> columns;
            w = columns_of(l, l.text, columns);
            if (w > most) {  // a table wider than the screen gets smaller letters, down to what can still be read
                l.text = std::max(std::floor(l.text * most / w), std::round(13 * f.ui));
                w = std::min(columns_of(l, l.text, columns), most);
            }
            for (const Row& row : l.rows) {
                std::vector<float> xs;
                float x = 0;
                for (size_t c = 0; c < row.size() && c < columns.size(); ++c) {
                    xs.push_back(x);
                    x += columns[c];
                }
                l.offsets.push_back(std::move(xs));
            }
        } else {
            float widest = 0;
            for (const Row& row : l.rows) {
                l.offsets.push_back(at_tab_stops(row, l.font, l.text));
                widest = std::max(widest, line_width(row, l.offsets.back(), l.font, l.text));
            }
            w = std::clamp(std::ceil(widest) + 2 * l.text_x + px(10), px(400), std::min(px(800), most));
        }
        l.w = std::max(w, buttons);
        const int count = items();
        l.inset = px(6);
        const float sight = std::min(kRowsInSight * l.row, std::floor(f.height * 0.62f / l.row) * l.row);
        l.view = std::min(std::max(1, count) * l.row, sight);
        l.all = l.row * static_cast<float>(count);
        l.box_h = l.view + 2 * l.inset;
        l.header_h = header ? px(kHeader) : 0;
        l.header_y = l.cap + px(kBoxIn) - px(4);
        l.box_y = l.cap + px(kBoxIn) + l.header_h;
        l.button_y = l.box_y + l.box_h + px(kButtonsGap);
    } else {
        // A message: SA-MP's tab stops, in the letters of its lists, a size larger than its 18 pixels. It breaks no line;
        // only one wider than the screen is broken here.
        l.font = f.font.list ? f.font.list : f.font.chat;
        l.text = l.font->FontSize;
        l.row = px(kLinePitch);
        l.text_x = px(kTextIn);
        const float room = most - 2 * l.text_x;
        float widest = 0;
        for (const Row& row : g_dialog.rows) {
            std::vector<float> xs = at_tab_stops(row, l.font, l.text);
            if (row.size() == 1 && line_width(row, xs, l.font, l.text) > room) {
                for (text::Rich& line : text::wrap(l.font, l.text, row[0].rich, room)) {
                    widest = std::max(widest, text::width(l.font, l.text, line));
                    l.rows.push_back({Cell{std::move(line), {}}});
                    l.offsets.push_back({0.0f});
                }
                continue;
            }
            widest = std::max(widest, line_width(row, xs, l.font, l.text));
            l.rows.push_back(row);
            l.offsets.push_back(std::move(xs));
        }
        l.w = std::max({std::ceil(widest) + 2 * l.text_x, px(300), buttons});
        l.all = l.row * static_cast<float>(l.rows.size());
        const float extra = input ? px(kFieldGap + kField) : 0;
        const float room_v = f.height * 0.85f - l.cap - px(kTextGap + kButtonsGap + kButtonH + kBottom) - extra;
        l.view = std::min(l.all, std::max(l.row, std::floor(room_v / l.row) * l.row));
        l.box_y = l.cap + px(kTextGap);
        l.box_h = l.view;
        float y = l.box_y + l.view;
        if (input) {
            l.field_h = px(kField);
            l.field_y = y + px(kFieldGap);
            y = l.field_y + l.field_h;
        }
        l.button_y = y + px(kButtonsGap);
    }
    l.h = l.button_y + l.button_h + px(kBottom);
}

void scroll_to_selected() {
    const float top = static_cast<float>(g_selected) * g_layout.row;
    g_scroll_to = std::clamp(g_scroll_to, top + g_layout.row - g_layout.view, top);
}

void take_key(const Key& k, double now) {
    if (!k.typed && (k.code == VK_RETURN || k.code == VK_ESCAPE)) {
        if (!k.repeat) respond(k.code == VK_RETURN ? 1 : 0, now);  // held since the last dialog: not meant for this one
        return;
    }
    if (is_input(g_dialog.style)) {
        if (k.typed) g_input.type(static_cast<wchar_t>(k.code));
        else g_input.key(k.code, k.ctrl, k.shift, g_dialog.style == kPassword);
        return;
    }
    if (k.typed) return;
    const int page = std::max(1, static_cast<int>(g_layout.view / g_layout.row) - 1);
    if (!is_list(g_dialog.style)) {
        const float step = k.code == VK_DOWN ? 1.0f : k.code == VK_UP ? -1.0f : k.code == VK_NEXT ? static_cast<float>(page)
                         : k.code == VK_PRIOR ? -static_cast<float>(page) : 0.0f;
        g_scroll_to += step * g_layout.row;
        return;
    }
    int to = g_selected;
    switch (k.code) {
    case VK_DOWN: ++to; break;
    case VK_UP: --to; break;
    case VK_NEXT: to += page; break;
    case VK_PRIOR: to -= page; break;
    case VK_HOME: to = 0; break;
    case VK_END: to = items() - 1; break;
    default: return;
    }
    g_selected = std::clamp(to, 0, std::max(0, items() - 1));
    scroll_to_selected();
}

// What the game thread has asked for since the last frame.
void follow(const overlay::Frame& f) {
    std::deque<Key> keys;
    bool fresh = false, hide = false;
    {
        std::lock_guard<std::mutex> lock(g_mutex);
        hide = std::exchange(g_hide_pending, false);
        fresh = std::exchange(g_have_pending, false);
        if (fresh) g_dialog = std::move(g_pending);
        else if (g_state == State::Open) g_selected_now = g_selected;
        keys.swap(g_keys);
    }
    if (fresh) {
        // One dialog after another, as in menus: no second fade.
        g_since = g_state == State::Closed ? f.time : f.time - kOpenTime;
        g_state = State::Open;
        g_answer = -1;
        g_selected = std::clamp(g_dialog.selected, 0, std::max(0, items() - 1));
        g_scroll = g_scroll_to = 0;
        g_drag_bar = g_drag_text = false;
        g_jump = true;
        g_input.clear();
        lay_out(f);
        if (is_list(g_dialog.style)) scroll_to_selected();
    } else if (hide && g_state == State::Open) {
        g_state = State::Closing;
        g_since = f.time - kHoldTime;
    }
    if (g_state == State::Closed) return;
    if (g_layout.width != f.width || g_layout.height != f.height || g_layout.ui != f.ui) {
        lay_out(f);
        if (is_list(g_dialog.style)) scroll_to_selected();
    }
    for (const Key& k : keys) {
        if (g_state != State::Open) break;
        take_key(k, f.time);
    }
}

bool inside(const ImVec2& p, const ImVec2& a, const ImVec2& b) { return p.x >= a.x && p.x < b.x && p.y >= a.y && p.y < b.y; }

void draw_cells(const overlay::Frame& f, size_t row, float x, float top, float alpha, bool head) {
    const Layout& l = g_layout;
    const Row& cells = l.rows[row];
    const std::vector<float>& xs = l.offsets[row];
    // A message has SA-MP's black edge round its letters.
    const text::Paint paint{is_list(g_dialog.style) || head ? 0.0f : std::max(1.0f, std::round(l.k)), alpha};
    ImFont* font = head ? f.font.chat : l.font;
    const float size = head ? f.font.chat->FontSize : l.text;
    for (size_t c = 0; c < cells.size() && c < xs.size(); ++c)
        text::draw(f.draw, font, size, ImVec2(std::round(x + xs[c]), std::round(top)), cells[c].rich, paint);
}

void draw_open(const overlay::Frame& f, float alpha, float lift, bool live) {
    const ImGuiIO& io = ImGui::GetIO();
    const Layout& l = g_layout;
    const float s = f.ui, hair = std::max(1.0f, std::round(s)), k = l.k;
    auto px = [k](float v) { return std::round(v * k); };
    const bool list = is_list(g_dialog.style), input = is_input(g_dialog.style), header = has_header();
    auto tint = [alpha](ImU32 c, float a = 1.0f) { return theme::fade(c, alpha * a); };

    // In the middle of the screen, caption included.
    const ImVec2 a(std::round((f.width - l.w) / 2), std::round((f.height - l.h) / 2 + lift));
    const ImVec2 b(a.x + l.w, a.y + l.h);
    theme::panel(f.draw, a, b, px(12), s, alpha);

    // The caption, a size larger than the text.
    if (!g_dialog.title.empty()) {
        ImFont* font = f.font.list ? f.font.list : f.font.chat;
        float size = font->FontSize;
        const float room = l.w - 2 * px(kTitleIn), w = text::width(font, size, g_dialog.title);
        if (w > room) size = std::max(std::floor(size * room / w), std::round(12 * s));
        text::draw(f.draw, font, size, ImVec2(a.x + px(kTitleIn), theme::top_of(font, size, a.y + l.cap / 2)), g_dialog.title,
                   {0, alpha});
    }
    f.draw->AddRectFilled(ImVec2(a.x + hair, a.y + l.cap), ImVec2(b.x - hair, a.y + l.cap + hair), tint(theme::kWhite, 0.09f));

    if (header)
        draw_cells(f, 0, a.x + l.text_x, theme::top_of(f.font.chat, f.font.chat->FontSize, a.y + l.header_y + l.header_h / 2),
                   alpha, true);

    // The list box, or the text of a message.
    const ImVec2 box0(a.x + l.box_x, a.y + l.box_y), box1(b.x - l.box_x, a.y + l.box_y + l.box_h);
    if (list) f.draw->AddRectFilled(box0, box1, tint(IM_COL32(0, 0, 0, 70)), px(8));
    const float y = box0.y + l.inset;  // of the first row

    // Scrolling: the wheel, the bar at the right, the keys.
    const float most = std::max(0.0f, l.all - l.view);
    const ImVec2 bar0(box1.x - px(10), y), bar1(box1.x - px(5), y + l.view);
    const float grip = most > 0 ? std::max(l.view * l.view / l.all, 36 * s) : 0;
    const bool over_bar = live && most > 0 && inside(io.MousePos, ImVec2(bar0.x - 4 * s, bar0.y), ImVec2(box1.x + 4 * s, bar1.y));
    if (live && most > 0) {
        if (io.MouseWheel != 0) g_scroll_to -= io.MouseWheel * 3 * l.row;
        const float at = y + (l.view - grip) * g_scroll / most;
        if (over_bar && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            g_drag_bar = true;
            g_grab = io.MousePos.y >= at && io.MousePos.y < at + grip ? io.MousePos.y - at : grip / 2;
        }
        if (!ImGui::IsMouseDown(ImGuiMouseButton_Left)) g_drag_bar = false;
        if (g_drag_bar) g_scroll = g_scroll_to = std::clamp((io.MousePos.y - g_grab - y) / (l.view - grip), 0.0f, 1.0f) * most;
    }
    g_scroll_to = std::clamp(g_scroll_to, 0.0f, most);
    // Like SA-MP, the list and its highlight are where they belong at once: nothing glides after the mouse.
    g_scroll = g_scroll_to;
    g_mark = static_cast<float>(g_selected) * l.row;
    g_jump = false;

    int answer = -1;
    if (l.view > 0) {
        // The rows: a selection inside the box, the letters a little further in.
        const ImVec2 view0(list ? box0.x + px(5) : a.x, y), view1(list ? box1.x - px(5) : b.x, y + l.view);
        const int count = static_cast<int>(l.rows.size()) - (header ? 1 : 0);
        const bool over_rows = live && list && !g_drag_bar && !over_bar && inside(io.MousePos, view0, view1);
        const int hovered = over_rows ? static_cast<int>((io.MousePos.y - y + g_scroll) / l.row) : -1;
        if (hovered >= 0 && hovered < count && ImGui::IsMouseClicked(ImGuiMouseButton_Left)) {
            if (hovered == g_selected && ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) answer = 1;
            g_selected = hovered;
            scroll_to_selected();
        }
        f.draw->PushClipRect(ImVec2(view0.x, y), ImVec2(view1.x, y + l.view), true);
        const float bar_room = most > 0 ? px(12) : 0;
        auto mark = [&](float top, ImU32 colour) {
            f.draw->AddRectFilled(ImVec2(view0.x, top), ImVec2(view1.x - bar_room, top + l.row), colour, px(6));
        };
        if (list && count > 0) {
            if (hovered >= 0 && hovered < count && hovered != g_selected)
                mark(y + static_cast<float>(hovered) * l.row - g_scroll, tint(theme::kWhite, 0.055f));
            const float top = y + g_mark - g_scroll;
            mark(top, tint(theme::kWhite, 0.12f));
            const float inset = px(6);
            f.draw->AddRectFilled(ImVec2(view0.x, top + inset), ImVec2(view0.x + std::max(2.0f, std::round(3 * s)), top + l.row - inset),
                                  tint(theme::accent_light()), 2 * s);
        }
        const int first = std::max(0, static_cast<int>(g_scroll / l.row));
        const int last = std::min(count - 1, static_cast<int>((g_scroll + l.view - 1) / l.row));
        for (int i = first; i <= last; ++i) {
            const float top = y + static_cast<float>(i) * l.row - g_scroll;
            draw_cells(f, static_cast<size_t>(i + (header ? 1 : 0)), a.x + l.text_x,
                       list ? theme::top_of(l.font, l.text, top + l.row / 2) : top, alpha, false);
        }
        f.draw->PopClipRect();
        if (most > 0) {
            const float at = y + (l.view - grip) * g_scroll / most;
            f.draw->AddRectFilled(ImVec2(bar0.x, at), ImVec2(bar1.x, at + grip),
                                  tint(theme::kWhite, g_drag_bar ? 0.55f : over_bar ? 0.42f : 0.28f), 3 * s);
        }
    }

    if (input) {
        // The edit box, as wide as the text.
        const float u = f.font.chat->FontSize;
        const ImVec2 field0(a.x + px(kBoxIn + 4), a.y + l.field_y), field1(b.x - px(kBoxIn + 4), a.y + l.field_y + l.field_h);
        f.draw->AddRectFilled(field0, field1, tint(IM_COL32(0, 0, 0, 120)), px(8));
        f.draw->AddRect(field0, field1, tint(theme::accent_light()), px(8), 0, hair);
        ui::TextField::Look look;
        look.font = l.font;
        look.size = l.text;
        look.colour = tint(theme::kWhite);
        look.selection = tint(theme::accent());
        look.caret = live ? tint(theme::kWhite) : 0;
        look.hidden = g_dialog.style == kPassword;
        // A hidden password does not show the wrong layout.
        const bool caps = keyboard::caps();
        const std::string mark = caps ? keyboard::layout() + " CAPS" : keyboard::layout();
        const float mark_size = std::round(0.72f * u);
        const float mark_w = f.font.chat->CalcTextSizeA(mark_size, FLT_MAX, 0.0f, mark.c_str()).x;
        const ImVec2 mark_at(std::round(field1.x - 0.6f * u - mark_w), std::round((field0.y + field1.y - mark_size) / 2));
        f.draw->AddText(f.font.chat, mark_size, mark_at,
                        caps ? tint(theme::accent_light()) : tint(theme::kWhite, 0.45f), mark.c_str());
        g_input.draw(f.draw, ImVec2(field0.x + px(12), field0.y), ImVec2(mark_at.x - std::round(0.5f * u), field1.y), look, f.time);
        if (live && ImGui::IsMouseClicked(ImGuiMouseButton_Left) && inside(io.MousePos, field0, field1)) {
            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left)) g_input.key('A', true, false);
            else {
                g_input.point(io.MousePos.x, look, false);
                g_drag_text = true;
            }
        } else if (g_drag_text) {
            g_drag_text = live && ImGui::IsMouseDown(ImGuiMouseButton_Left);
            if (g_drag_text) g_input.point(io.MousePos.x, look, true);
        }
    }

    // The buttons side by side in the middle, as in SA-MP.
    const std::string* labels[2] = {&g_dialog.button1, &g_dialog.button2};
    const bool both = !labels[0]->empty() && !labels[1]->empty();
    const float gap = l.button_gap;
    float x = std::round((a.x + b.x - (both ? 2 * l.button_w + gap : l.button_w)) / 2);
    for (int i = 0; i < 2; ++i) {
        if (labels[i]->empty()) continue;
        const ImVec2 p(x, a.y + l.button_y);
        // The first is the one Enter presses.
        const theme::ButtonLook look{f.font.chat, std::round(0.45f * f.font.chat->FontSize), alpha, i == 0, live, g_answer == 1 - i};
        if (theme::button(f.draw, p, ImVec2(p.x + l.button_w, p.y + l.button_h), labels[i]->c_str(), look))
            answer = i == 0 ? 1 : 0;
        x += l.button_w + gap;
    }
    if (live && answer >= 0) respond(answer, f.time);
}

// table: a tab list, where a run of tabs is one gap and tabs at the ends are none, as in SA-MP.
Row split(const std::string& line, bool table, uint32_t& colour, bool keep_colour, text::Coding coding) {
    Row row;
    size_t start = 0;
    while (true) {
        if (table) start = std::min(line.find_first_not_of('\t', start), line.size());
        const size_t tab = line.find('\t', start);
        const std::string part = line.substr(start, tab == std::string::npos ? std::string::npos : tab - start);
        if (!table || !part.empty()) row.push_back({text::parse(part, colour, coding), text::strip_codes(part)});
        if (keep_colour) colour = text::parse(part + ".", colour).back().rgb;  // it goes on in the next line
        if (tab == std::string::npos || (table && line.find_first_not_of('\t', tab) == std::string::npos)) return row;
        start = tab + 1;
    }
}

}  // namespace

void show(int id, int style, const std::string& title, const std::string& button1, const std::string& button2,
          const std::string& body, int selected) {
    if (id < 0) {  // a server closes its own dialogs, not the menus of the client
        if (!is_local()) hide();
        return;
    }
    Dialog d;
    d.id = id;
    d.style = std::clamp(style, 0, 5);
    d.selected = selected;
    const text::Coding coding = id >= kLocal ? text::Coding::Utf8 : text::Coding::Server;
    d.title = text::parse(title, kTitleColour, coding);
    d.button1 = text::plain(text::parse(button1, 0, coding));
    d.button2 = text::plain(text::parse(button2, 0, coding));
    const bool list = is_list(d.style), table = d.style == kTabList || d.style == kTabListHeaders;
    size_t columns = 0;            // of a tab list: as many as its first line has, 4 at most
    uint32_t carry = kTextColour;  // a colour of a message goes on in its next lines
    for (size_t start = 0; start <= body.size();) {
        const size_t end = std::min(body.find('\n', start), body.size());
        std::string line = body.substr(start, end - start);
        if (!line.empty() && line.back() == '\r') line.pop_back();
        start = end + 1;
        // A list has no item for an empty line, nor a message a row for the newline at its end.
        if (list ? line.empty() : end >= body.size() && line.empty()) continue;
        const bool head = d.style == kTabListHeaders && d.rows.empty();
        uint32_t colour = !list ? carry : head ? kTextColour : kItemColour;
        Row row = split(line, table, colour, !list, coding);
        if (!list) carry = colour;
        if (table) {
            if (row.empty()) continue;
            if (columns == 0) columns = std::min<size_t>(row.size(), 4);
            if (row.size() > columns) row.resize(columns);
        }
        d.rows.push_back(std::move(row));
    }
    SLOG("dialog: show %d, style %d, %zu lines", id, d.style, d.rows.size());
    std::lock_guard<std::mutex> lock(g_mutex);
    g_pending = std::move(d);
    g_have_pending = true;
    g_hide_pending = false;
    g_keys.clear();  // meant for the one before
    g_id = id;
    g_selected_now = selected;
    g_open = true;
}

void hide() {
    std::lock_guard<std::mutex> lock(g_mutex);
    g_have_pending = false;
    g_hide_pending = true;
    g_open = false;
}

bool is_open() { return g_open; }

bool is_local() { return g_id >= kLocal; }

int selected() { return g_selected_now; }

bool wants_pointer() { return g_open || GetTickCount64() - g_answered_at < kPointerStaysMs; }

void take_responses(std::vector<Response>& out) {
    std::lock_guard<std::mutex> lock(g_mutex);
    out.swap(g_responses);
    g_responses.clear();
}

bool handle_message(const MSG& msg) {
    const size_t key = msg.wParam & 0xFF;
    if (msg.message == WM_KEYUP || msg.message == WM_SYSKEYUP) {
        const bool hide = g_swallowed.test(key);
        g_swallowed.reset(key);
        return hide;
    }
    if (!g_open || !overlay::hud_visible() || (msg.message != WM_KEYDOWN && msg.message != WM_CHAR)) return false;
    Key k;
    k.typed = msg.message == WM_CHAR;
    k.code = static_cast<int>(k.typed ? msg.wParam & 0xFFFF : key);
    k.repeat = (msg.lParam & 0x40000000) != 0;
    k.ctrl = GetKeyState(VK_CONTROL) < 0 && GetKeyState(VK_MENU) >= 0;  // AltGr = Ctrl + Alt
    k.shift = GetKeyState(VK_SHIFT) < 0;
    if (!k.typed) {
        // A key held since before the dialog: the game has seen the press and needs the release.
        if (!k.repeat) g_swallowed.set(key);
        if (key != VK_RETURN && key != VK_ESCAPE) TranslateMessage(&msg);
    }
    std::lock_guard<std::mutex> lock(g_mutex);
    if (g_keys.size() < 512) g_keys.push_back(k);
    return true;
}

void draw(const overlay::Frame& f) {
    follow(f);
    if (g_state == State::Closed) return;
    const float t = static_cast<float>(g_state == State::Open ? (f.time - g_since) / kOpenTime
                                                              : std::max(0.0, (f.time - g_since - kHoldTime) / kCloseTime));
    if (g_state == State::Closing && t >= 1) {
        g_state = State::Closed;
        return;
    }
    const float alpha = g_state == State::Open ? theme::ease(t) : 1 - t;
    draw_open(f, alpha, g_state == State::Open ? (1 - alpha) * 14 * f.ui : 0, g_state == State::Open && !chat::typing());
}

}  // namespace sampde::dialog
