#include "servertext.h"

#include <windows.h>

#include <atomic>
#include <cwchar>

namespace sampde::text {
namespace {

constexpr UINT kCyrillic = 1251, kThai = 874, kBaltic = 1257;

constexpr UINT automatic_code_page(UINT acp, UINT locale_code_page) {
    if (acp == kThai || locale_code_page == kThai) return kThai;
    if (acp == kBaltic || (acp == CP_UTF8 && locale_code_page == kBaltic)) return kBaltic;
    return kCyrillic;
}
static_assert(automatic_code_page(874, 874) == 874 && automatic_code_page(1257, 1257) == 1257);
static_assert(automatic_code_page(CP_UTF8, 874) == 874 && automatic_code_page(CP_UTF8, 1257) == 1257);
static_assert(automatic_code_page(1252, 874) == 874);
static_assert(automatic_code_page(1252, 1252) == 1251 && automatic_code_page(CP_UTF8, 1252) == 1251);

std::atomic<UINT> g_chosen{0};

UINT server_code_page() {
    if (const UINT chosen = g_chosen) return chosen;
    static const UINT code_page = []() -> UINT {
        const UINT acp = GetACP();
        wchar_t name[8] = {};
        const UINT locale_code_page = GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE, name, 8)
                                          ? static_cast<UINT>(std::wcstoul(name, nullptr, 10)) : 0;
        return automatic_code_page(acp, locale_code_page);
    }();
    return code_page;
}

std::wstring widen(const std::string& text, UINT code_page) {
    const int len = static_cast<int>(text.size());
    const int n = MultiByteToWideChar(code_page, 0, text.data(), len, nullptr, 0);
    std::wstring out(static_cast<size_t>(n > 0 ? n : 0), L'\0');
    if (n > 0) MultiByteToWideChar(code_page, 0, text.data(), len, out.data(), n);
    return out;
}

std::string narrow(const std::wstring& text, UINT code_page) {
    const int len = static_cast<int>(text.size());
    const int n = WideCharToMultiByte(code_page, 0, text.data(), len, nullptr, 0, nullptr, nullptr);
    std::string out(static_cast<size_t>(n > 0 ? n : 0), '\0');
    if (n > 0) WideCharToMultiByte(code_page, 0, text.data(), len, out.data(), n, nullptr, nullptr);
    return out;
}

}  // namespace

void use_code_page(unsigned code_page) { g_chosen = code_page; }

bool servers_are_thai() { return server_code_page() == kThai; }

std::u16string letters_of_servers() {
    const UINT code_page = server_code_page();
    std::u16string letters;
    if (code_page == CP_UTF8) {  // any: those of Europe
        for (char16_t c = 0x00A0; c <= 0x017F; ++c) letters += c;
        for (char16_t c = 0x0370; c <= 0x045F; ++c) letters += c;
        return letters;
    }
    for (int byte = 0x80; byte < 0x100; ++byte) {
        const char one = static_cast<char>(byte);
        wchar_t c = 0;
        if (MultiByteToWideChar(code_page, MB_ERR_INVALID_CHARS, &one, 1, &c, 1) == 1 && c >= 0xA0 && (c < 0xE000 || c > 0xF8FF))
            letters += static_cast<char16_t>(c);
    }
    return letters;
}

std::string utf8_from_server(const std::string& server_text) { return narrow(widen(server_text, server_code_page()), CP_UTF8); }
std::string to_server(const std::string& utf8_text) { return narrow(widen(utf8_text, CP_UTF8), server_code_page()); }
std::wstring widen_server(const std::string& server_text) { return widen(server_text, server_code_page()); }
std::string utf8(const std::wstring& text) { return narrow(text, CP_UTF8); }
std::wstring widen_utf8(const char* utf8_text) { return widen(utf8_text ? utf8_text : "", CP_UTF8); }

}  // namespace sampde::text
