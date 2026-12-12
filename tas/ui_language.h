#pragma once

#include <windows.h>

#include <cwchar>
#include <string>
#include "jp_telemetry.h"

namespace ui {
inline bool SimplifiedChinese() {
    static const bool selected = [] {
        wchar_t language[16]{};
        const auto length = GetEnvironmentVariableW(L"VCTAS_UI_LANGUAGE", language, ARRAYSIZE(language));
        if (length && length < ARRAYSIZE(language)) {
            if (std::wcscmp(language, L"zh-CN") == 0)
                return true;
            if (std::wcscmp(language, L"en") == 0)
                return false;
        }
        const LANGID system = GetUserDefaultUILanguage();
        return PRIMARYLANGID(system) == LANG_CHINESE &&
            (SUBLANGID(system) == SUBLANG_CHINESE_SIMPLIFIED || SUBLANGID(system) == SUBLANG_CHINESE_SINGAPORE);
    }();
    return selected;
}

inline const wchar_t* Text(const wchar_t* english, const wchar_t* simplified) {
    return SimplifiedChinese() ? simplified : english;
}

inline std::wstring MovieTime(unsigned frame) {
    const auto seconds = jp::MovieSeconds(frame);
    wchar_t formatted[32];
    swprintf_s(formatted, L"%02u:%02u", seconds / 60, seconds % 60);
    return formatted;
}
}
