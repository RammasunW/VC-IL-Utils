#pragma once

#include "jp_input.h"

#include <cwchar>
#include <string>
#include <string_view>

namespace jp {
inline void AppendInputLabel(std::wstring& list, std::wstring_view label, std::wstring_view separator = L", ") {
    if (!list.empty())
        list += separator;
    list += label;
}

inline bool KeyDown(const std::array<std::uint8_t, 0x270>& keyboard, std::size_t offset) {
    return keyboard[offset] != 0 || keyboard[offset + 1] != 0;
}

inline std::wstring KeyLabel(unsigned key) {
    if (key == ' ')
        return L"Space";
    if (key >= 0x21 && key <= 0x7e)
        return std::wstring(1, static_cast<wchar_t>(key));
    wchar_t hex[8];
    swprintf_s(hex, L"0x%02X", key);
    return hex;
}

enum class KeyChange { Held, Pressed, Released };

inline std::wstring KeyboardText(const InputStates& input, KeyChange change) {
    auto includes = [&](std::size_t offset) {
        const bool before = KeyDown(input.keyboardOld, offset);
        const bool after = KeyDown(input.keyboardNew, offset);
        switch (change) {
        case KeyChange::Pressed: return after && !before;
        case KeyChange::Released: return before && !after;
        default: return after;
        }
    };
    std::wstring keys;
    for (unsigned i = 0; i < 12; ++i)
        if (includes(i * 2))
            AppendInputLabel(keys, L"F" + std::to_wstring(i + 1));
    for (unsigned i = 0; i < 256; ++i)
        if (includes(0x18 + i * 2))
            AppendInputLabel(keys, KeyLabel(i));

    constexpr const wchar_t* special[]{L"Esc", L"Insert", L"Delete", L"Home", L"End", L"Page Up", L"Page Down",
        L"Up", L"Down", L"Left", L"Right", L"Scroll Lock", L"Pause", L"Num Lock", L"Num /", L"Num *", L"Num -",
        L"Num +", L"Num Enter", L"Num .", L"Num 1", L"Num 2", L"Num 3", L"Num 4", L"Num 5", L"Num 6",
        L"Num 7", L"Num 8", L"Num 9", L"Num 0", L"Backspace", L"Tab", L"Caps Lock", L"Enter",
        L"Left Shift", L"Right Shift", L"Shift (combined)", L"Left Ctrl", L"Right Ctrl", L"Left Alt", L"Right Alt",
        L"Left Win", L"Right Win", L"Menu"};
    static_assert(0x218 + std::size(special) * 2 == 0x270);
    for (unsigned i = 0; i < std::size(special); ++i)
        if (includes(0x218 + i * 2))
            AppendInputLabel(keys, special[i]);
    return keys;
}

inline std::wstring MouseAxisText(float value) {
    wchar_t delta[40];
    swprintf_s(delta, L"%+.9g", static_cast<double>(value));
    return delta;
}

inline std::wstring MouseButtonsText(const MouseBuffer& mouse) {
    constexpr const wchar_t* names[]{L"Left", L"Right", L"Middle", L"Wheel Up", L"Wheel Down", L"X1", L"X2"};
    std::wstring buttons;
    for (unsigned i = 0; i < std::size(names); ++i)
        if (mouse[i])
            AppendInputLabel(buttons, names[i]);
    return buttons;
}

inline std::wstring MouseText(const MouseBuffer& mouse) {
    auto text = L"X " + MouseAxisText(MouseAxis(mouse, mouseXOffset)) + L"   Y " + MouseAxisText(MouseAxis(mouse, mouseYOffset));
    const auto buttons = MouseButtonsText(mouse);
    if (!buttons.empty())
        text += L"   |   " + buttons;
    return text;
}

inline std::wstring ControllerText(const std::array<std::uint8_t, 0x2A>& pad) {
    constexpr const wchar_t* names[]{L"Left X", L"Left Y", L"Right X", L"Right Y", L"L1", L"L2", L"R1", L"R2",
        L"D-pad Up", L"D-pad Down", L"D-pad Left", L"D-pad Right", L"Start", L"Select", L"Square", L"Triangle",
        L"Cross", L"Circle", L"L3", L"R3", L"Radio Skip"};
    std::wstring state;
    for (unsigned i = 0; i < std::size(names); ++i) {
        const auto bits = static_cast<std::uint16_t>(pad[i * 2] | (pad[i * 2 + 1] << 8));
        const auto value = std::bit_cast<std::int16_t>(bits);
        if (value)
            AppendInputLabel(state, std::wstring(names[i]) + L" " + std::to_wstring(value));
    }
    return state;
}

inline std::wstring KeyboardEventsText(const KeyboardEvents& events) {
    std::wstring keys;
    for (unsigned i = 0; i < events.count; ++i)
        AppendInputLabel(keys, KeyLabel(events.keys[i]), L" ");
    return keys;
}
}
