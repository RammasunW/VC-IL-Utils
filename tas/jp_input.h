#pragma once

#include <array>
#include <bit>
#include <cmath>
#include <cstdint>
#include <type_traits>

namespace jp {

constexpr unsigned captureLimit = 1000;
constexpr char inputHeader[] = "timerFrame\tpath\tuserPause\tcodePause\tkeyboardOld\tkeyboardNew"
                               "\tmouseOld\tmouseNew\tcontrollerOld\tcontrollerNew";
enum Capture : long { CaptureIdle, CaptureRequest, CaptureActive, CaptureStop };

struct InputStates {
    std::array<std::uint8_t, 0x270> keyboardOld, keyboardNew;
    // Seven button bytes followed by the two retail float bit patterns.
    std::array<std::uint8_t, 15> mouseOld, mouseNew;
    std::array<std::uint8_t, 0x2A> controllerOld, controllerNew;
    bool operator==(const InputStates&) const = default;
};

inline unsigned InputDifferenceMask(const InputStates& expected, const InputStates& actual) {
    return (actual.keyboardOld != expected.keyboardOld ? 1U : 0U) |
           (actual.keyboardNew != expected.keyboardNew ? 2U : 0U) |
           (actual.mouseOld != expected.mouseOld ? 4U : 0U) |
           (actual.mouseNew != expected.mouseNew ? 8U : 0U) |
           (actual.controllerOld != expected.controllerOld ? 16U : 0U) |
           (actual.controllerNew != expected.controllerNew ? 32U : 0U);
}

struct WorldInputSample {
    std::uint64_t digest;
    bool recorded;
    bool operator==(const WorldInputSample&) const = default;
};

// The JP intro script can clear input as it returns control to the player.
// Each affected channel must have been cleared, and replay checks the world digest.
inline bool MatchesInputRelease(const InputStates& pads, const InputStates& world) {
    const auto sameOrCleared = [](const auto& before, const auto& after) {
        return after == before || after == std::remove_cvref_t<decltype(after)>{};
    };
    return sameOrCleared(pads.keyboardOld, world.keyboardOld) &&
           sameOrCleared(pads.keyboardNew, world.keyboardNew) &&
           sameOrCleared(pads.mouseOld, world.mouseOld) &&
           sameOrCleared(pads.mouseNew, world.mouseNew) &&
           sameOrCleared(pads.controllerOld, world.controllerOld) &&
           sameOrCleared(pads.controllerNew, world.controllerNew);
}

inline std::uint64_t WorldInputDigest(const InputStates& input) {
    std::uint64_t digest = 14695981039346656037ULL;
    const auto add = [&](const auto& channel) {
        for (const auto byte : channel) {
            digest ^= byte;
            digest *= 1099511628211ULL;
        }
    };
    add(input.keyboardOld);
    add(input.keyboardNew);
    add(input.mouseOld);
    add(input.mouseNew);
    add(input.controllerOld);
    add(input.controllerNew);
    return digest;
}

inline bool MatchesWorldInput(const InputStates& pads, const InputStates& world,
                              WorldInputSample expected, bool cutsceneSkipAccepted, bool controlsReturned = false) {
    return expected.recorded ?
        (cutsceneSkipAccepted || (controlsReturned && MatchesInputRelease(pads, world))) &&
            WorldInputDigest(world) == expected.digest : world == pads;
}

struct KeyboardEvents {
    std::array<std::uint8_t, 128> keys{};
    std::uint8_t count{};
    bool operator==(const KeyboardEvents&) const = default;
};

struct RetailMovieStep {
    static constexpr std::uint8_t write = 1, read = 2;
    std::uint64_t savedClip, openedClip;
    std::uint32_t timerDelta, milliseconds, endFrame;
    std::uint8_t modeBefore, modeAfter, files;

    bool Active() const { return modeBefore || modeAfter || files; }
    bool operator==(const RetailMovieStep&) const = default;
};

struct PopulationBudget {
    // 0 means unknown or not sampled, 1 means below 2 ms, 2 means at least 2 ms.
    std::uint8_t streaming, population;
    bool operator==(const PopulationBudget&) const = default;
    bool Matches(PopulationBudget observed) const {
        return (!streaming || streaming == observed.streaming) && (!population || population == observed.population);
    }
};

struct InputSample {
    std::uint32_t timerFrame;
    std::uint8_t frontend, userPause, codePause;
    InputStates input;
    KeyboardEvents keyboardEvents;
    WorldInputSample worldInput;
    RetailMovieStep retail;
    PopulationBudget budget;
};

using MouseBuffer = std::array<std::uint8_t, 15>;
constexpr unsigned mouseXOffset = 7, mouseYOffset = 11;

inline float MouseAxis(const MouseBuffer& mouse, unsigned offset) {
    std::uint32_t bits = 0;
    for (unsigned i = 0; i < 4; ++i)
        bits |= static_cast<std::uint32_t>(mouse[offset + i]) << (8 * i);
    return std::bit_cast<float>(bits);
}

inline void SetMouseAxes(MouseBuffer& mouse, float x, float y) {
    auto set = [&](unsigned offset, float value) {
        const auto bits = std::bit_cast<std::uint32_t>(value);
        for (unsigned i = 0; i < 4; ++i)
            mouse[offset + i] = static_cast<std::uint8_t>(bits >> (8 * i));
    };
    set(mouseXOffset, x);
    set(mouseYOffset, y);
}

inline bool FiniteMouseAxes(const MouseBuffer& mouse) {
    return std::isfinite(MouseAxis(mouse, mouseXOffset)) && std::isfinite(MouseAxis(mouse, mouseYOffset));
}

}
