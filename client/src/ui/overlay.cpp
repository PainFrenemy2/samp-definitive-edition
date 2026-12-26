#include "perf.h"
#include "settings.h"
#include "ui/netstats.h"
#include "ui/nowplaying.h"
#include "ui/overlay.h"
#include "ui/scoreboard.h"
#include "ui/screenshot.h"

#include <d3d11.h>
#include <dxgi1_4.h>
#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_freetype.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <mutex>
#include <string>
#include <utility>
#include <vector>

#include "config.h"
#include "hooks.h"
#include "debuglog.h"
#include "lang.h"
#include "log.h"
#include "ui/assets.h"
#include "ui/chat.h"
#include "ui/classselect.h"
#include "ui/curtain.h"
#include "ui/dialog.h"
#include "ui/editor.h"
#include "ui/kills.h"
#include "ui/palette.h"
#include "ui/labels.h"
#include "ui/letters.h"
#include "ui/loading.h"
#include "ui/previews.h"
#include "ui/pointer.h"
#include "ui/servermenu.h"
#include "ui/textdraws.h"

#define STB_IMAGE_IMPLEMENTATION
#define STB_IMAGE_STATIC
#define STBI_ONLY_JPEG
#define STBI_ONLY_PNG
#define STBI_NO_STDIO
#pragma warning(push, 0)
#pragma warning(disable : 4505)
#include <stb_image.h>
#pragma warning(pop)

namespace sampde::overlay {
namespace {

using PresentFn = HRESULT(STDMETHODCALLTYPE*)(IDXGISwapChain*, UINT, UINT);
PresentFn o_present = nullptr;

HMODULE g_self = nullptr;
std::atomic<bool> g_active{false};
std::atomic<bool> g_failed{false};
std::atomic<bool> g_hud_visible{true};
std::mutex g_mutex;  // Present may move between threads while the game loads

// Render state, guarded by g_mutex.
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
UINT g_font_height = 0;
int g_font_step = 0, g_font_texts = 0;
Fonts g_fonts;
double g_last_time = 0;
double g_sampled_at = 0;
bool g_game_visible = false;
// Hinted glyphs snap their stems to whole pixels: sharp small text, like SA-MP's GDI fonts.
unsigned g_font_flags = ImGuiFreeTypeBuilderFlags_LightHinting;

template <typename T>
void release(T*& p) {
    if (p) p->Release();
    p = nullptr;
}

double seconds() {
    static const double period = [] {
        LARGE_INTEGER f;
        QueryPerformanceFrequency(&f);
        return 1.0 / static_cast<double>(f.QuadPart);
    }();
    LARGE_INTEGER t;
    QueryPerformanceCounter(&t);
    return static_cast<double>(t.QuadPart) * period;
}

// The fonts stay in memory: the atlas is built anew whenever the picture gets another height.
struct FontFile {
    const char* path;
    std::vector<uint8_t> data;
};
FontFile g_arial = {"Common/Fonts/arialbd.ufont", {}};
FontFile g_bank = {"Common/Fonts/BankGothicMdBT.ufont", {}};
FontFile g_pricedown = {"Common/Fonts/ru-PRICEDOWNGTAVINT.ufont", {}};
FontFile g_beckett = {"Common/Fonts/RUS_Beckett-KanzleiCYRegular.ufont", {}};
FontFile g_beckett_latin = {"Common/Fonts/Beckett.ufont", {}};  // the game's own Latin Beckett: no Cyrillic in it
std::vector<uint8_t> g_segoe;  // from Windows
std::vector<uint8_t> g_thai;   // from Windows
struct AsianFont {
    std::string name;
    std::vector<uint8_t> data;
} g_asian;  // from Windows too, only for texts written in such letters
int g_font_tries = 0;
double g_fonts_read_at = 0;

bool is_font(const std::vector<uint8_t>& data) {
    static constexpr uint8_t kTrueType[4] = {0, 1, 0, 0};
    return data.size() > 1024 && (!memcmp(data.data(), kTrueType, 4) || !memcmp(data.data(), "OTTO", 4) || !memcmp(data.data(), "true", 4) ||
                                  !memcmp(data.data(), "ttcf", 4));
}

// Reads the files that are still missing. True: the atlas has to be built again.
bool read_fonts(double now) {
    bool changed = false, missing = false;
    for (FontFile* file : {&g_arial, &g_bank, &g_pricedown, &g_beckett, &g_beckett_latin}) {
        if (!file->data.empty()) continue;
        std::vector<uint8_t> data = assets::read(file->path);
        if (is_font(data)) {
            file->data = std::move(data);
            changed = true;
        } else {
            missing = true;
        }
    }
    g_font_tries = missing ? g_font_tries + 1 : 1000;
    g_fonts_read_at = now;
    if (!missing) SLOG("overlay: the game's own fonts are in use");
    return changed;
}

// A font that comes with Windows.
std::vector<uint8_t> read_system_font(const char* name) {
    char dir[MAX_PATH] = {};
    GetWindowsDirectoryA(dir, MAX_PATH);
    const std::string path = std::string(dir) + "\\Fonts\\" + name;
    const HANDLE f = CreateFileA(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING, 0, nullptr);
    if (f == INVALID_HANDLE_VALUE) return {};
    std::vector<uint8_t> data(GetFileSize(f, nullptr));
    DWORD got = 0;
    if (!ReadFile(f, data.data(), static_cast<DWORD>(data.size()), &got, nullptr) || got != data.size() || !is_font(data)) data.clear();
    CloseHandle(f);
    return data;
}

// Windows' font for Chinese, Japanese or Korean. The same sign looks different in each of them, so the language decides.
const std::vector<uint8_t>& asian_font(const std::string& tag) {
    const auto is = [&tag](const char* start) { return _strnicmp(tag.c_str(), start, strlen(start)) == 0; };
    const char* name = is("ja") ? "YuGothB.ttc" : is("ko") ? "malgunbd.ttf" : is("zh-Hant") || is("zh-TW") || is("zh-HK") ? "msjhbd.ttc" : "msyhbd.ttc";
    if (g_asian.name != name) g_asian = {name, read_system_font(name)};
    return g_asian.data;
}

float zoom(int font_step) { return 1.0f + 0.1f * static_cast<float>(font_step); }

void load_fonts(UINT height, double now) {
    // Latin and Cyrillic of code page 1251, its punctuation, arrows; and what the client's own texts are written with.
    static const ImWchar servers[] = {0x0020, 0x00FF, 0x0401, 0x045F, 0x0490, 0x0491, 0x2010, 0x2044, 0x20AC,
                                      0x20AC, 0x2116, 0x2116, 0x2122, 0x2122, 0x2190, 0x2193, 0};
    static const ImWchar thai_letters[] = {0x0E01, 0x0E5B, 0};
    static ImVector<ImWchar> ranges;  // read when the atlas is built, on the next frame
    const int texts = lang::version();
    const std::u16string letters = lang::letters();
    const bool thai = text::servers_are_thai() || std::any_of(letters.begin(), letters.end(), [](char16_t c) {
        return c >= 0x0E00 && c <= 0x0E7F;
    });
    ImFontGlyphRangesBuilder builder;
    builder.AddRanges(servers);
    if (thai) builder.AddRanges(thai_letters);
    for (const char16_t c : text::letters_of_servers()) builder.AddChar(static_cast<ImWchar>(c));
    for (const char16_t c : letters) builder.AddChar(static_cast<ImWchar>(c));
    ranges.clear();
    builder.BuildRanges(&ranges);
    const ImWchar* const all = ranges.Data;
    const bool asian = std::any_of(letters.begin(), letters.end(), [](char16_t c) { return c >= 0x2E80 && c < 0xFFE0; });
    if (g_font_tries < 1000) read_fonts(now);
    if (g_arial.data.empty()) g_arial.data = read_system_font("arialbd.ttf");
    if (g_segoe.empty()) g_segoe = read_system_font("seguisb.ttf");

    if (thai && g_thai.empty()) g_thai = read_system_font("tahomabd.ttf");
    if (thai && g_thai.empty()) g_thai = read_system_font("LeelawUI.ttf");

    ImFontAtlas* atlas = ImGui::GetIO().Fonts;
    atlas->Clear();
    const float scale = static_cast<float>(height) / 1080.0f;
    const int step = settings::get(settings::Key::FontStep);
    auto add = [&](const std::vector<uint8_t>& file, float size, const ImWchar* ranges, unsigned hinting) {
        ImFontConfig cfg;
        cfg.FontDataOwnedByAtlas = false;
        cfg.FontBuilderFlags = hinting;
        cfg.OversampleH = cfg.OversampleV = 1;
        cfg.PixelSnapH = true;
        size = std::max(10.0f, std::round(size * scale));
        auto from = [&](const std::vector<uint8_t>& one) {
            return atlas->AddFontFromMemoryTTF(const_cast<uint8_t*>(one.data()), static_cast<int>(one.size()), size, &cfg, ranges);
        };
        static const std::vector<uint8_t> none;
        // The other faces are for the letters this one has not got.
        const std::vector<uint8_t>* const faces[] = {&file, &g_arial.data, &g_segoe, &g_thai, asian ? &asian_font(lang::tag()) : &none};
        ImFont* font = nullptr;
        for (const std::vector<uint8_t>* one : faces) {
            if (one->empty() || (one == &file && font)) continue;
            cfg.MergeMode = font != nullptr;
            ImFont* added = from(*one);
            if (!font) font = added;
        }
        return font ? font : atlas->AddFontDefault();
    };
    // Small text gets its stems snapped to whole pixels, the large letters keep their shapes.
    constexpr unsigned kShapes = ImGuiFreeTypeBuilderFlags_NoHinting;
    g_fonts.chat = add(g_arial.data, static_cast<float>(config().chat_font_size) * zoom(step), all, g_font_flags);
    g_fonts.list = add(g_arial.data, static_cast<float>(config().chat_font_size) * zoom(step) * 20.0f / 18.0f, all, g_font_flags);
    g_fonts.text = add(g_segoe, 20.0f * zoom(step), all, g_font_flags);
    g_fonts.title = add(g_segoe, 23.0f * zoom(step), all, g_font_flags);
    static const ImWchar figures[] = {0x0020, 0x0020, 0x0027, 0x0027, 0x002C, 0x0039, 0x0048, 0x0048,
                                      0x00A0, 0x00A0, 0x2019, 0x2019, 0};  // and "H" to centre them by
    g_fonts.figure = add(g_segoe, 42.0f * zoom(step), figures, kShapes);
    // SA's four fonts for text draws and game texts, in the faces this game draws them with (its Beckett_Font,
    // Arial_Font, BankGothic__Font and PRICEDOWN_Font). Its Beckett has no Cyrillic; the Russian Beckett it uses for
    // that fills in.
    letters::set_font(0, g_beckett_latin.data.empty() ? &g_beckett.data : &g_beckett_latin.data, &g_beckett.data);
    letters::set_font(1, &g_arial.data, &g_arial.data);
    letters::set_font(2, &g_bank.data, &g_bank.data);
    letters::set_font(3, &g_pricedown.data, &g_pricedown.data);
    ImGui::GetIO().FontDefault = g_fonts.text;
    ImGui_ImplDX11_InvalidateDeviceObjects();  // the font texture is rebuilt on the next frame
    ImGui::GetStyle().MouseCursorScale = std::max(1.0f, scale);
    g_font_height = height;
    g_font_step = step;
    g_font_texts = texts;
}

bool init_renderer(IDXGISwapChain* chain) {
    if (FAILED(chain->GetDevice(__uuidof(ID3D11Device), reinterpret_cast<void**>(&g_device)))) {
        SLOG("overlay: the swap chain is not Direct3D 11, overlay disabled");
        return false;
    }
    g_device->GetImmediateContext(&g_context);
    ImGui::CreateContext();
    ImGuiIO& io = ImGui::GetIO();
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;
    io.MouseDoubleClickTime = static_cast<float>(GetDoubleClickTime()) / 1000.0f;  // as long as Windows allows
    if (!ImGui_ImplDX11_Init(g_device, g_context)) {
        SLOG("overlay: ImGui_ImplDX11_Init failed");
        return false;
    }
    DXGI_SWAP_CHAIN_DESC desc = {};
    chain->GetDesc(&desc);
    SLOG("overlay: drawing on a %ux%u swap chain, format %d, windowed %d", desc.BufferDesc.Width,
         desc.BufferDesc.Height, desc.BufferDesc.Format, desc.Windowed);
    pointer::set_window(desc.OutputWindow);
    return true;
}

// Looks at a grid of small blocks of the game's picture. Waits for the GPU, so it only runs
// a few times per second while the loading screen is up.
bool picture_visible(ID3D11Texture2D* back, const D3D11_TEXTURE2D_DESC& desc) {
    constexpr UINT kCols = 12, kRows = 7, kBlock = 4;
    const bool ten_bit = desc.Format == DXGI_FORMAT_R10G10B10A2_UNORM;
    const bool eight_bit = desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM || desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM ||
                           desc.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB ||
                           desc.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
    if (desc.SampleDesc.Count != 1 || (!ten_bit && !eight_bit)) return true;  // cannot tell

    D3D11_TEXTURE2D_DESC sd = {};
    sd.Width = kCols * kBlock;
    sd.Height = kRows * kBlock;
    sd.MipLevels = sd.ArraySize = 1;
    sd.Format = desc.Format;
    sd.SampleDesc.Count = 1;
    sd.Usage = D3D11_USAGE_STAGING;
    sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    ID3D11Texture2D* staging = nullptr;
    if (FAILED(g_device->CreateTexture2D(&sd, nullptr, &staging))) return true;
    for (UINT r = 0; r < kRows; ++r) {
        for (UINT c = 0; c < kCols; ++c) {
            const UINT x = (2 * c + 1) * desc.Width / (2 * kCols);
            const UINT y = (2 * r + 1) * desc.Height / (2 * kRows);
            const D3D11_BOX box = {x, y, 0, x + kBlock, y + kBlock, 1};
            g_context->CopySubresourceRegion(staging, 0, c * kBlock, r * kBlock, 0, back, 0, &box);
        }
    }
    int lit = 0;
    D3D11_MAPPED_SUBRESOURCE map = {};
    if (SUCCEEDED(g_context->Map(staging, 0, D3D11_MAP_READ, 0, &map))) {
        for (UINT r = 0; r < kRows; ++r) {
            for (UINT c = 0; c < kCols; ++c) {
                const auto* row = static_cast<const uint8_t*>(map.pData) + static_cast<size_t>(r * kBlock) * map.RowPitch;
                uint32_t px;
                memcpy(&px, row + static_cast<size_t>(c * kBlock) * 4, 4);
                uint32_t peak = 0;
                for (int ch = 0; ch < 3; ++ch) {
                    peak = std::max(peak, ten_bit ? (px >> (10 * ch + 2)) & 0xFF : (px >> (8 * ch)) & 0xFF);
                }
                if (peak > 20) ++lit;
            }
        }
        g_context->Unmap(staging, 0);
    }
    staging->Release();
    return lit * 10 >= static_cast<int>(kCols * kRows);  // a tenth of the screen
}

std::atomic<int> g_budget{0}, g_used{0};

void look_at_card(double now) {
    static double next = 0;
    static IDXGIAdapter3* adapter = nullptr;
    static bool looked = false;
    if (now < next) return;
    next = now + 2.0;
    if (!looked) {
        looked = true;
        IDXGIDevice* device = nullptr;
        IDXGIAdapter* one = nullptr;
        DXGI_ADAPTER_DESC desc = {};
        if (SUCCEEDED(g_device->QueryInterface(__uuidof(IDXGIDevice), reinterpret_cast<void**>(&device))) && SUCCEEDED(device->GetAdapter(&one)) &&
            SUCCEEDED(one->GetDesc(&desc)) && desc.DedicatedVideoMemory >> 30)
            one->QueryInterface(__uuidof(IDXGIAdapter3), reinterpret_cast<void**>(&adapter));
        release(one);
        release(device);
    }
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    if (!adapter || FAILED(adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info))) return;
    g_used = static_cast<int>(info.CurrentUsage >> 20);
    g_budget = static_cast<int>(info.Budget >> 20);
}

bool render(IDXGISwapChain* chain) {
    if (!g_device && !init_renderer(chain)) return false;
    debuglog::count(debuglog::Counter::Draw);

    ID3D11Texture2D* back = nullptr;
    if (FAILED(chain->GetBuffer(0, __uuidof(ID3D11Texture2D), reinterpret_cast<void**>(&back)))) return true;
    D3D11_TEXTURE2D_DESC desc = {};
    back->GetDesc(&desc);
    ID3D11RenderTargetView* target = nullptr;
    // Nothing is kept between frames: a leftover view would make the game's ResizeBuffers fail.
    if (desc.Width < 64 || desc.Height < 64 || FAILED(g_device->CreateRenderTargetView(back, nullptr, &target))) {
        back->Release();
        return true;
    }

    static UINT shown_width = 0, shown_height = 0;
    if (desc.Width != shown_width || desc.Height != shown_height) {
        if (shown_width) SLOG("overlay: the picture is %ux%u now", desc.Width, desc.Height);
        shown_width = desc.Width;
        shown_height = desc.Height;
    }

    const double now = seconds();
    if (loading::wants_visibility() && now - g_sampled_at >= 0.1) {
        g_sampled_at = now;
        g_game_visible = picture_visible(back, desc);
    }
    look_at_card(now);
    if (g_hud_visible) curtain::keep(g_device, g_context, back, desc, now);
    else curtain::forget();

    // The archives are open by the first frame. Should they not be, the fonts come a little later.
    const bool fonts_late = g_font_tries < 10 && g_font_height && now - g_fonts_read_at >= 1.0 && read_fonts(now);
    if (g_font_height != desc.Height || g_font_step != settings::get(settings::Key::FontStep) || g_font_texts != lang::version() || fonts_late)
        load_fonts(desc.Height, now);
    ImGuiIO& io = ImGui::GetIO();
    io.DisplaySize = ImVec2(static_cast<float>(desc.Width), static_cast<float>(desc.Height));
    io.DeltaTime = static_cast<float>(std::clamp(now - g_last_time, 0.0001, 0.25));
    g_last_time = now;
    pointer::before_frame(io.DisplaySize.x, io.DisplaySize.y);
    textdraws::before_frame();
    letters::before_frame();
    ImGui_ImplDX11_NewFrame();
    ImGui::NewFrame();

    Frame f;
    f.draw = ImGui::GetBackgroundDrawList();
    f.width = io.DisplaySize.x;
    f.height = io.DisplaySize.y;
    f.scale = f.height / 1080.0f;
    f.ui = f.scale * zoom(g_font_step);
    f.font = g_fonts;
    f.time = now;
    f.dt = io.DeltaTime;
    f.game_visible = g_game_visible;
    if (g_hud_visible) {
        labels::draw(f);
        curtain::draw(f);
        editor::draw(f);
        textdraws::draw(f);
        servermenu::draw(f);
        kills::draw(f);
        nowplaying::draw(f);
        classselect::draw(f);
        chat::draw(f);
        netstats::draw(f);
        scoreboard::draw(f);
        dialog::draw(f);
        palette::draw(f);
    }
    loading::draw(f);

    ImGui::Render();
    previews::render(g_device, g_context);  // the model pictures the text draws above show
    ID3D11RenderTargetView* old_targets[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
    ID3D11DepthStencilView* old_depth = nullptr;
    g_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_targets, &old_depth);
    g_context->OMSetRenderTargets(1, &target, nullptr);
    ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());  // restores the rest of the state itself
    g_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, old_targets, old_depth);
    for (auto*& t : old_targets) release(t);
    release(old_depth);
    if (screenshot::wanted()) screenshot::take(g_device, g_context, back);
    release(target);
    release(back);
    return true;
}

// An exception in our drawing must not take the game down.
bool render_guarded(IDXGISwapChain* chain) {
    __try {
        return render(chain);
    } __except (EXCEPTION_EXECUTE_HANDLER) {
        SLOG("overlay: exception %#lx while drawing", GetExceptionCode());
        return false;
    }
}

// Holds the picture back until its turn when the player wants fewer of them (/fpslimit).
void limit_fps() {
    static double next = 0;
    static const HANDLE timer =
        CreateWaitableTimerExW(nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    const int limit = settings::get(settings::Key::FpsLimit);
    if (limit <= 0) return;
    const double step = 1.0 / limit;
    const double now = seconds();
    if (next < now - step || next > now + step) next = now;  // the first one, or late
    const double left = next - now;
    if (left > 0.0015) {
        LARGE_INTEGER due;
        due.QuadPart = -static_cast<LONGLONG>((left - 0.001) * 1e7);  // relative, in 100 ns
        if (timer && SetWaitableTimer(timer, &due, 0, nullptr, nullptr, FALSE)) WaitForSingleObject(timer, 100);
        else if (left > 0.003) Sleep(static_cast<DWORD>((left - 0.002) * 1000));
    }
    while (seconds() < next) YieldProcessor();
    next += step;
}

HRESULT STDMETHODCALLTYPE hk_present(IDXGISwapChain* chain, UINT sync, UINT flags) {
    if (!g_failed && !(flags & DXGI_PRESENT_TEST)) {
        std::lock_guard<std::mutex> lock(g_mutex);
        perf::Scope t(perf::Part::Overlay);
        if (render_guarded(chain)) {
            g_active = true;
        } else {
            g_failed = true;
            g_active = false;
            SLOG("overlay: disabled");
        }
    }
    if (!(flags & DXGI_PRESENT_TEST)) {
        limit_fps();
        perf::frame();
    }
    return o_present(chain, sync, flags);
}

// The address of IDXGISwapChain::Present, taken from a throw-away swap chain: all D3D11 swap
// chains share one vtable.
void* find_present() {
    HMODULE d3d11 = LoadLibraryW(L"d3d11.dll");
    if (!d3d11) return nullptr;
    auto create = reinterpret_cast<PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN>(
        GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
    if (!create) return nullptr;

    HWND wnd = CreateWindowExW(0, L"STATIC", L"", WS_POPUP, 0, 0, 8, 8, nullptr, nullptr, nullptr, nullptr);
    DXGI_SWAP_CHAIN_DESC desc = {};
    desc.BufferCount = 1;
    desc.BufferDesc.Width = desc.BufferDesc.Height = 8;
    desc.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    desc.OutputWindow = wnd;
    desc.SampleDesc.Count = 1;
    desc.Windowed = TRUE;
    IDXGISwapChain* chain = nullptr;
    ID3D11Device* device = nullptr;
    ID3D11DeviceContext* context = nullptr;
    const HRESULT hr = create(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0, D3D11_SDK_VERSION, &desc,
                              &chain, &device, nullptr, &context);
    void* present = nullptr;
    if (SUCCEEDED(hr)) {
        present = (*reinterpret_cast<void***>(chain))[8];
    } else {
        SLOG("overlay: no probe swap chain (%#lx)", hr);
    }
    release(chain);
    release(context);
    release(device);
    if (wnd) DestroyWindow(wnd);
    return present;
}

}  // namespace

bool install(HMODULE self) {
    g_self = self;
    void* present = find_present();
    if (!present) return false;
    return hooks::attach("IDXGISwapChain::Present", present, "", reinterpret_cast<void*>(&hk_present),
                         reinterpret_cast<void**>(&o_present));
}

bool active() { return g_active; }

ID3D11Device* device() { return g_device; }

void set_hud_visible(bool visible) { g_hud_visible = visible; }

bool hud_visible() { return g_hud_visible; }

VideoMemory video_memory() { return {g_budget, g_used}; }

void set_font_flags(unsigned flags) { g_font_flags = flags; }

Texture load_texture(int resource_id) {
    HRSRC res = FindResourceW(g_self, MAKEINTRESOURCEW(resource_id), MAKEINTRESOURCEW(10));  // RT_RCDATA
    HGLOBAL handle = res ? LoadResource(g_self, res) : nullptr;
    const void* data = handle ? LockResource(handle) : nullptr;
    if (!data) {
        SLOG("overlay: resource %d not found", resource_id);
        return {};
    }
    int w = 0, h = 0, channels = 0;
    stbi_uc* pixels = stbi_load_from_memory(static_cast<const stbi_uc*>(data),
                                            static_cast<int>(SizeofResource(g_self, res)), &w, &h, &channels, 4);
    if (!pixels) {
        SLOG("overlay: resource %d: %s", resource_id, stbi_failure_reason());
        return {};
    }
    txd::Image image;
    image.name = "resource " + std::to_string(resource_id);
    image.format = txd::Format::BGRA8;
    image.width = w;
    image.height = h;
    image.pitch = static_cast<uint32_t>(w) * 4;
    image.data.assign(pixels, pixels + static_cast<size_t>(image.pitch) * static_cast<size_t>(h));
    for (size_t i = 0; i < image.data.size(); i += 4) std::swap(image.data[i], image.data[i + 2]);
    stbi_image_free(pixels);
    return create_texture(image, true);
}

Texture create_texture(const txd::Image& image, bool shrinks) {
    Texture out;
    if (!g_device || image.width <= 0 || image.height <= 0 || image.data.empty()) return out;
    D3D11_TEXTURE2D_DESC desc = {};
    desc.Width = static_cast<UINT>(image.width);
    desc.Height = static_cast<UINT>(image.height);
    desc.MipLevels = desc.ArraySize = 1;
    switch (image.format) {
    case txd::Format::BC1: desc.Format = DXGI_FORMAT_BC1_UNORM; break;
    case txd::Format::BC2: desc.Format = DXGI_FORMAT_BC2_UNORM; break;
    case txd::Format::BC3: desc.Format = DXGI_FORMAT_BC3_UNORM; break;
    case txd::Format::BGRA8: desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM; break;
    }
    const bool blocks = image.format != txd::Format::BGRA8;
    if (blocks && (image.width % 4 || image.height % 4)) {
        SLOG("overlay: texture %s is %dx%d, not whole blocks, skipped", image.name.c_str(), image.width, image.height);
        return out;
    }
    desc.SampleDesc.Count = 1;
    desc.Usage = D3D11_USAGE_DEFAULT;
    desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    const bool mips = shrinks && !blocks;  // the GPU cannot make compressed levels
    if (mips) {
        desc.MipLevels = 0;
        desc.BindFlags |= D3D11_BIND_RENDER_TARGET;
        desc.MiscFlags = D3D11_RESOURCE_MISC_GENERATE_MIPS;
    }
    const D3D11_SUBRESOURCE_DATA init = {image.data.data(), image.pitch, 0};
    ID3D11Texture2D* tex = nullptr;
    if (FAILED(g_device->CreateTexture2D(&desc, mips ? nullptr : &init, &tex))) {
        SLOG("overlay: texture %s: CreateTexture2D failed", image.name.c_str());
        return out;
    }
    if (mips) g_context->UpdateSubresource(tex, 0, nullptr, image.data.data(), image.pitch, 0);
    if (SUCCEEDED(g_device->CreateShaderResourceView(tex, nullptr, &out.view))) {
        out.width = image.width;
        out.height = image.height;
        if (mips) g_context->GenerateMips(out.view);
    }
    tex->Release();
    return out;
}

void update_texture(const Texture& texture, int x, int y, int width, int height, const uint8_t* pixels) {
    if (!texture.view || width <= 0 || height <= 0) return;
    ID3D11Resource* resource = nullptr;
    texture.view->GetResource(&resource);
    const D3D11_BOX box = {static_cast<UINT>(x), static_cast<UINT>(y), 0, static_cast<UINT>(x + width), static_cast<UINT>(y + height), 1};
    g_context->UpdateSubresource(resource, 0, &box, pixels, static_cast<UINT>(width) * 4, 0);
    resource->Release();
}

void free_texture(Texture& texture) {
    release(texture.view);
    texture = Texture();
}

}  // namespace sampde::overlay
