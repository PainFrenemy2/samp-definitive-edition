#pragma once

#include <string>

// Server text uses the selected code page. Automatic mode recognises Thai and Baltic system locales and otherwise uses
// Cyrillic; the player can choose a code page explicitly in samp-de.ini.
namespace sampde::text {

void use_code_page(unsigned code_page);  // at the start, before any text is read; 0: as above
bool servers_are_thai();
std::u16string letters_of_servers();  // what else than ASCII the code page has, for the fonts

std::string utf8_from_server(const std::string& server_text);
std::string to_server(const std::string& utf8_text);
std::wstring widen_server(const std::string& server_text);
std::string utf8(const std::wstring& text);
std::wstring widen_utf8(const char* utf8_text);

}  // namespace sampde::text
