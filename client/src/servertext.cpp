#include "servertext.h"

#include <windows.h>

#include <cwchar>

#include "config.h"

namespace sampde::text {
namespace {

constexpr UINT kCyrillic = 1251, kThai = 874;  // Windows-874 and TIS-620 share the byte mapping for Thai letters

UINT server_code_page() {
    if (config().text_code_page > 0) return static_cast<UINT>(config().text_code_page);
    static const UINT code_page = []() -> UINT {
        if (GetACP() == kThai) return kThai;
        // The system locale is still Thai when Windows uses UTF-8 as its ACP.
        wchar_t name[8] = {};
        if (GetLocaleInfoW(LOCALE_SYSTEM_DEFAULT, LOCALE_IDEFAULTANSICODEPAGE, name, 8) && std::wcscmp(name, L"874") == 0) return kThai;
        return kCyrillic;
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

bool servers_are_thai() { return server_code_page() == kThai; }

std::string utf8_from_server(const std::string& server_text) { return narrow(widen(server_text, server_code_page()), CP_UTF8); }
std::string to_server(const std::string& utf8_text) { return narrow(widen(utf8_text, CP_UTF8), server_code_page()); }
std::wstring widen_server(const std::string& server_text) { return widen(server_text, server_code_page()); }
std::string utf8(const std::wstring& text) { return narrow(text, CP_UTF8); }
std::wstring widen_utf8(const char* utf8_text) { return widen(utf8_text ? utf8_text : "", CP_UTF8); }

}  // namespace sampde::text
