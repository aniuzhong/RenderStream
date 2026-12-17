#pragma once

#include <string>

#include <winsock2.h>
#include <Windows.h>

namespace rs::utils {

inline std::string wstring_to_utf8(const std::wstring& w) {
    if (w.empty())
        return {};
    const int len = WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                                        nullptr, 0, nullptr, nullptr);
    if (len <= 0)
        return {};
    std::string s(static_cast<size_t>(len), '\0');
    WideCharToMultiByte(CP_UTF8, 0, w.data(), static_cast<int>(w.size()),
                        s.data(), len, nullptr, nullptr);
    return s;
}

inline std::wstring utf8_to_wstring(const std::string& u) {
    if (u.empty())
        return {};
    const int len = MultiByteToWideChar(CP_UTF8, 0, u.data(), static_cast<int>(u.size()),
                                        nullptr, 0);
    if (len <= 0)
        return {};
    std::wstring w(static_cast<size_t>(len), L'\0');
    MultiByteToWideChar(CP_UTF8, 0, u.data(), static_cast<int>(u.size()),
                        w.data(), len);
    return w;
}

} // namespace rs::utils
