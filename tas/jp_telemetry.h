#pragma once

#include <array>
#include <cstdint>

namespace jp {
constexpr std::uint32_t MovieSeconds(std::uint32_t frame) {
    return frame / 30;
}

constexpr std::uint32_t FramesForGameMilliseconds(std::uint32_t ms) {
    return static_cast<std::uint32_t>((static_cast<std::uint64_t>(ms) * 30 + 999) / 1000);
}

constexpr std::uint32_t PhoneDelayRemaining(std::uint32_t gameMs, std::uint32_t start, std::uint32_t delay) {
    const auto elapsed = gameMs - start;
    // CELL tests elapsed > delay, so equality still needs one game millisecond.
    return elapsed <= delay ? delay - elapsed + 1 : 0;
}

enum class PhoneState : std::uint8_t { Unavailable, Locked, WaitingToArm, Active, Delayed, Blocked, Eligible };
enum class DialogueState : std::uint8_t { Idle, Loading, Playing, Finished };

struct PhoneTelemetry {
    PhoneState state;
    std::uint32_t startMs, delayMs, remainingFrames;
    bool operator==(const PhoneTelemetry&) const = default;
};

struct DialogueTelemetry {
    std::array<char, 9> name;
    std::uint32_t remainingFrames;
    DialogueState state;
    bool timed, estimate;
    bool operator==(const DialogueTelemetry&) const = default;
};

struct KeptVehicleTelemetry {
    std::uint32_t pointer, registeredMs, ageMs;
    std::uint16_t model;
    std::array<char, 21> name;
    bool live;
    bool operator==(const KeptVehicleTelemetry&) const = default;
};

struct ScriptTelemetry {
    std::array<char, 9> name;
    std::uint32_t instruction, waitMs;
    std::uint16_t opcode;
    bool operator==(const ScriptTelemetry&) const = default;
};

struct MemoryTelemetry {
    bool available, missionFlagValid;
    std::int32_t missionFlag;
    PhoneTelemetry phone;
    std::array<DialogueTelemetry, 2> dialogue;
    std::array<KeptVehicleTelemetry, 2> vehicles;
    std::array<ScriptTelemetry, 3> scripts;
    unsigned scriptCount;
    bool operator==(const MemoryTelemetry&) const = default;
};

enum class VehicleState : std::uint8_t { OnFoot, Inside, Entering, Exiting };
enum class WeaponState : std::uint8_t { Unknown, Ready, Firing, Reloading, OutOfAmmo };
enum class MovementControl : std::uint8_t { Unavailable, Ready, Locked, Cutscene, Limited };

constexpr MovementControl MovementState(std::uint16_t disabled, bool cutsceneOnly, bool player,
                                        bool normalMovement) {
    if (cutsceneOnly)
        return MovementControl::Cutscene;
    if (disabled)
        return MovementControl::Locked;
    if (!player)
        return MovementControl::Unavailable;
    return normalMovement ? MovementControl::Ready : MovementControl::Limited;
}

constexpr bool UsesOnFootMovement(std::uint32_t state) {
    switch (state) {
    case 0: case 1: case 8: case 9: case 16: case 17: case 22: case 36:
        return true;
    default:
        return false;
    }
}

enum class CutsceneSkip : long { Inactive, Loading, Waiting, Ready, Accepted };

constexpr bool IsCutsceneLoading(std::uint32_t stage) { return stage >= 1 && stage <= 4; }

constexpr CutsceneSkip CutsceneSkipForNextUpdate(bool running, std::uint32_t stage, bool accepted,
                                               bool cameraLoaded, bool flyby, bool finale) {
    if (!running)
        return IsCutsceneLoading(stage) ? CutsceneSkip::Loading : CutsceneSkip::Inactive;
    if (accepted)
        return CutsceneSkip::Accepted;
    if (stage >= 1 && stage <= 3)
        return CutsceneSkip::Loading;
    // JP clears loading stage 4 at the beginning of the update, before checking input.
    return (stage == 0 || stage == 4) && cameraLoaded && flyby && !finale ? CutsceneSkip::Ready :
                                                                        CutsceneSkip::Waiting;
}

struct PickupCycle {
    unsigned current, next;
    bool operator==(const PickupCycle&) const = default;
};

constexpr PickupCycle PickupPhases(std::uint32_t gameFrame) {
    return {gameFrame % 6 + 1, (gameFrame + 1) % 6 + 1};
}

struct WeaponTelemetry {
    WeaponState state{};
    std::uint8_t slot{}, type{};
    std::uint32_t loaded{}, total{}, reloadMs{};
    bool operator==(const WeaponTelemetry&) const = default;
};

struct GameplayTelemetry {
    bool valid{}, inVehicle{}, velocityValid{};
    bool cutsceneOnly{};
    VehicleState vehicleState{};
    MovementControl movement{};
    std::uint16_t vehicleModel{}, controlMask{};
    std::array<float, 3> velocity{};
    WeaponTelemetry weapon{};
    bool operator==(const GameplayTelemetry&) const = default;
};

inline std::uint32_t WeaponTimerRemaining(std::uint32_t deadline, std::uint32_t gameMs) {
    // The JP weapon update waits until game time is strictly greater than the deadline.
    if (deadline < gameMs)
        return 0;
    const auto delay = deadline - gameMs;
    return delay == UINT32_MAX ? delay : delay + 1;
}

inline std::uint32_t AmmoSpent(const WeaponTelemetry& before, const WeaponTelemetry& after) {
    if (before.state == WeaponState::Unknown || after.state == WeaponState::Unknown ||
        before.type < 12 || before.slot != after.slot || before.type != after.type || before.total <= after.total)
        return 0;
    return before.total - after.total;
}

inline bool CanEstimateShot(const GameplayTelemetry& before, const GameplayTelemetry& after) {
    const auto& previous = before.weapon;
    const auto& weapon = after.weapon;
    return before.valid && after.valid && before.vehicleState == after.vehicleState && before.inVehicle == after.inVehicle &&
           previous.slot == weapon.slot && previous.type == weapon.type &&
           weapon.type >= 17 && weapon.type <= 33 && weapon.type != 31 &&
           (previous.state == WeaponState::Ready || previous.state == WeaponState::Firing) &&
           (weapon.state == WeaponState::Ready || weapon.state == WeaponState::Firing) &&
           weapon.loaded && weapon.total && weapon.loaded <= previous.loaded && weapon.total <= previous.total;
}

struct ShotTiming {
    bool tracking{};
    std::uint32_t nextFrames{};
    bool operator==(const ShotTiming&) const = default;
};

class ShotCadence {
public:
    void Observe(std::uint32_t frame, bool held, std::uint32_t ammoSpent) {
        if (!held || ammoSpent > 1) {
            *this = {};
            return;
        }
        if (tracking_ && frame != frame_ + 1)
            *this = {};
        frame_ = frame;
        tracking_ = true;
        if (ammoSpent == 1) {
            if (haveShot_) {
                const auto gap = frame - shot_;
                stable_ = gap == interval_;
                interval_ = gap;
            }
            shot_ = frame;
            haveShot_ = true;
        } else if (stable_ && frame - shot_ >= interval_) {
            stable_ = false;
            interval_ = 0;
        }
    }

    ShotTiming Timing() const {
        return {tracking_, stable_ ? interval_ - (frame_ - shot_) : 0};
    }

private:
    std::uint32_t frame_{}, shot_{}, interval_{};
    bool tracking_{}, haveShot_{}, stable_{};
};
}
