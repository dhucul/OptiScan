#pragma once
#include <cstdint>
#include <fstream>
#include <string>
#include <string_view>

namespace CueValidation {
inline constexpr std::streamoff maxBytes = 16 * 1024 * 1024;
// Last representable two-digit absolute time is 99:59:74, including the lead-out.
inline constexpr uint32_t maxProgram = 100 * 60 * 75 - 1 - 150;

inline bool Number(std::wstring_view token, int& result) {
    if (token.empty() || token.size() > 2) return false;
    result = 0;
    for (auto c : token) {
        if (c < L'0' || c > L'9') return false;
        result = result * 10 + (c - L'0');
    }
    return true;
}
inline bool Time(std::wstring_view text, uint32_t& frames, std::string& error) {
    const auto a = text.find(L':');
    const auto b = a == text.npos ? text.npos : text.find(L':', a + 1);
    int mm, ss, ff;
    if (b == text.npos || !Number(text.substr(0, a), mm) ||
        !Number(text.substr(a+1, b-a-1), ss) || !Number(text.substr(b+1), ff) ||
        ss >= 60 || ff >= 75) {
        error = "invalid MM:SS:FF (expected 0..99, 0..59, 0..74)";
        return false;
    }
    frames = (mm * 60u + ss) * 75u + ff;
    return true;
}
inline bool Read(std::ifstream& in, std::string& bytes) {
    in.seekg(0, std::ios::end);
    const std::streamoff n = in.tellg();
    if (n <= 0 || n > maxBytes) return false;
    bytes.resize(static_cast<size_t>(n));
    in.seekg(0);
    return in.read(bytes.data(), n) && in.peek() == std::char_traits<char>::eof() && !in.bad();
}
}
