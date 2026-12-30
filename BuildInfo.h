#pragma once

#include <windows.h>
#include <ctime>
#include <cwchar>
#include <string>

// Identify the image in this process, regardless of the working directory,
// installer location or which program launched it.
namespace BuildInfo {
inline std::wstring ExecutablePath() {
    std::wstring path(MAX_PATH,L'\0');
    for (;;) {
        const DWORD length=GetModuleFileNameW(nullptr,path.data(),static_cast<DWORD>(path.size()));
        if (!length) return L"unavailable";
        if (length<path.size()) {
            path.resize(length);
            return path;
        }
        if (path.size()>=32768) return L"unavailable";
        path.resize(path.size()*2);
    }
}

// Use the final link timestamp from the loaded EXE. A translation unit's
// __DATE__/__TIME__ can be stale after an incremental build. File dates can
// change when the EXE is copied. Reproducible images may store a hash here.
inline DWORD LinkTimestamp() {
    const auto* base=reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
    if (!base) return 0;
    const auto* dos=reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
    if (dos->e_magic!=IMAGE_DOS_SIGNATURE) return 0;
    const auto* nt=reinterpret_cast<const IMAGE_NT_HEADERS*>(base+dos->e_lfanew);
    if (nt->Signature!=IMAGE_NT_SIGNATURE) return 0;
    const auto& debug=nt->OptionalHeader.DataDirectory[IMAGE_DIRECTORY_ENTRY_DEBUG];
    const auto* entries=reinterpret_cast<const IMAGE_DEBUG_DIRECTORY*>(base+debug.VirtualAddress);
    for (size_t i=0;i<debug.Size/sizeof(*entries);++i)
        if (entries[i].Type==IMAGE_DEBUG_TYPE_REPRO) return 0;
    return nt->FileHeader.TimeDateStamp;
}

inline std::wstring FormatTimestamp(DWORD stamp) {
    const __time64_t seconds=stamp;
    std::tm utc{};
    wchar_t text[32]{};
    if (!stamp || stamp==MAXDWORD || _gmtime64_s(&utc,&seconds) ||
        !std::wcsftime(text,32,L"%Y-%m-%d %H:%M:%S UTC",&utc)) return L"unavailable";
    return text;
}

inline std::string Utf8(const std::wstring& text) {
    const int length=static_cast<int>(text.size());
    const int bytes=WideCharToMultiByte(CP_UTF8,0,text.data(),length,nullptr,0,nullptr,nullptr);
    std::string result(bytes,'\0');
    if (!bytes || !WideCharToMultiByte(CP_UTF8,0,text.data(),length,result.data(),bytes,nullptr,nullptr))
        return "unavailable";
    return result;
}

struct Details {
    std::wstring startup;
    std::string log, csv;
};

inline Details Describe(const std::wstring& path,DWORD stamp) {
#ifdef _DEBUG
    constexpr auto configuration=L"Debug x64";
#else
    constexpr auto configuration=L"Release x64";
#endif
    const auto time=FormatTimestamp(stamp);
    const auto build=time+L"  |  "+configuration;
    return {
        L"Executable: "+path+L"\r\nBuild date/time: "+build+L"\r\n",
        Utf8(L"# Executable: "+path+L"\n# Build date/time: "+build+L"\n"),
        Utf8(L"# executable="+path+L"\n# build_utc="+time+L"\n# configuration="+configuration+L"\n")
    };
}

inline const Details& Current() {
    static const auto details=Describe(ExecutablePath(),LinkTimestamp());
    return details;
}
}
