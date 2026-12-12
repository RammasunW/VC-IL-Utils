#include "probe_control.h"
#include "control_hud.h"
#include "jp_input_display.h"
#include "jp_movie_file.h"
#include "ui_language.h"

#include <bcrypt.h>
#include <array>
#include <bit>
#include <charconv>
#include <chrono>
#include <climits>
#include <cstdio>
#include <deque>
#include <filesystem>
#include <fstream>
#include <map>
#include <memory>
#include <optional>
#include <sstream>
#include <set>
#include <stdexcept>
#include <string>
#include <string_view>
#include <utility>
#include <unordered_set>
#include <vector>

namespace {
struct Hotkey { int id; UINT key; };
constexpr UINT freezeVk = VK_INSERT, stepVk = VK_NEXT;
constexpr Hotkey frameKeys[]{{1, freezeVk}, {2, stepVk}, {6, VK_PRIOR}};
constexpr Hotkey sessionKeys[]{{3, VK_F4}, {4, VK_F8}, {5, VK_F10}};
constexpr int rewindKey = 7;
constexpr int mouseModeKey = 8;
constexpr int saveDriveCheckpointKey = 9;
constexpr int rewindDriveCheckpointKey = 10;
constexpr int seekKey = 11;
constexpr int timelineKey = 12;
constexpr int continuousKey = 13;
constexpr int continuousShiftKey = 14;
constexpr int cursorLockKey = 14;
constexpr int modifiedStepBase = 0x100;
constexpr UINT allStepModifiers = MOD_SHIFT | MOD_CONTROL | MOD_ALT;
constexpr UINT stepModifiers[]{MOD_SHIFT, MOD_CONTROL, MOD_ALT, MOD_SHIFT | MOD_CONTROL,
                               MOD_SHIFT | MOD_ALT, MOD_CONTROL | MOD_ALT, allStepModifiers};
constexpr int mouseKeyBase = 0x110;
constexpr int coarseMouseKeyBase = 0x120;
struct MouseKey { UINT key; int x, y; };
constexpr MouseKey mouseKeys[]{{VK_NUMPAD5, 0, 0}, {VK_NUMPAD4, -1, 0}, {VK_NUMPAD6, 1, 0},
                               {VK_NUMPAD8, 0, -1}, {VK_NUMPAD2, 0, 1}};
constexpr int mouseLimit = 1024;
enum Pending { None, Step, ReplayStep, Save, Load, FinishSave, FinishLoad, AwaitCursor, Drive, Rewind };
using SlotFingerprint = tas::Digest;
using InputFingerprint = std::array<unsigned long long, 6>;

struct Checkpoint {
    jp::ControlBoundary boundary;
    SlotFingerprint slot;
    std::optional<DWORD> rngSeed;
    std::optional<InputFingerprint> importedInput;
};
using SavedTimelinePoints = std::map<LONG, SlotFingerprint>;

using RecordingClock = std::chrono::steady_clock;

struct ContinuousRecording {
    RecordingClock::time_point started;
    LONG startFrame, lastFrame;
    LONG timerFrame, milliseconds;
    DWORD clockRemainder;
    const char* stopReason = nullptr;
    bool needsRestore = false;
    bool stepAfterStop = false;
};

struct TimelineReview {
    bool alternate;
    LONG start, end;
    RecordingClock::time_point started;
    bool stop = false;
    std::wstring failure;
};

// The provider polls physical key state. Keep each press long enough to be seen
// by its frozen main loop and let it observe release before the next command.
class ProviderKey {
public:
    ~ProviderKey() { Release(); }
    ProviderKey() = default;
    ProviderKey(const ProviderKey&) = delete;
    ProviderKey& operator=(const ProviderKey&) = delete;

    bool Start(WORD key, HWND game, ULONGLONG now) {
        if (!Ready(now) || GetForegroundWindow() != game || (GetAsyncKeyState(key) & 0x8000))
            return false;
        if (!Send(key, 0))
            return false;
        held_ = key;
        deadline_ = now + 75;
        return true;
    }

    void Poll(ULONGLONG now, bool focused) {
        if (held_ && (now >= deadline_ || !focused)) {
            Release();
            deadline_ = now + 40;
        }
    }

    bool Ready(ULONGLONG now) const { return !held_ && now >= deadline_; }

private:
    static bool Send(WORD key, DWORD flags) {
        INPUT input{};
        input.type = INPUT_KEYBOARD;
        input.ki.wVk = key;
        input.ki.dwFlags = flags;
        return SendInput(1, &input, sizeof(input)) == 1;
    }

    void Release() {
        if (held_ && Send(held_, KEYEVENTF_KEYUP))
            held_ = 0;
    }

    WORD held_ = 0;
    ULONGLONG deadline_ = 0;
};

bool IsStep(Pending pending) { return pending == Step || pending == ReplayStep; }

void Note(const char* text) {
    std::puts(text);
    std::fflush(stdout);
}

class DpiContext {
public:
    explicit DpiContext(DPI_AWARENESS_CONTEXT context) : previous_(SetThreadDpiAwarenessContext(context)) {}
    ~DpiContext() { if (previous_) SetThreadDpiAwarenessContext(previous_); }
private:
    DPI_AWARENESS_CONTEXT previous_;
};

enum class GameWindowStyle { Default, Framed, Borderless };
struct GameWindowOptions {
    GameWindowStyle style;
    std::optional<POINT> position;
    bool sspWindowed;
};

std::optional<GameWindowOptions> ReadGameWindowOptions(const std::filesystem::path& path) {
    if (!std::filesystem::exists(path))
        return {};
    std::ifstream file(path);
    std::string marker, extra;
    int style = 0, place = 0, ssp = 0;
    POINT position{};
    if (!(file >> marker >> style >> place >> position.x >> position.y >> ssp) || marker != "VCTASJP-WINDOW1" ||
        style < 0 || style > 2 || place < 0 || place > 1 ||
        ssp < 0 || ssp > 1 ||
        position.x < SHRT_MIN || position.x > SHRT_MAX || position.y < SHRT_MIN || position.y > SHRT_MAX ||
        file >> extra || !file.eof())
        throw std::runtime_error("Invalid game window settings.");
    return GameWindowOptions{static_cast<GameWindowStyle>(style), place ? std::optional{position} : std::nullopt,
                             ssp != 0};
}

std::optional<bool> ReadGamePresentation(const std::filesystem::path& path) {
    std::ifstream file(path);
    std::optional<bool> windowed;
    bool presented = false;
    for (std::string line; std::getline(file, line);) {
        if (line.find(" CreateDevice ok: ") != std::string::npos)
            windowed = line.find(" windowed=1 ") != std::string::npos;
        if (line.find(" present #") != std::string::npos)
            presented = true;
    }
    return presented ? windowed : std::nullopt;
}

bool HasGameTitleBar(HWND game) {
    return (GetWindowLongPtrW(game, GWL_STYLE) & WS_CAPTION) == WS_CAPTION;
}

bool ApplyGameWindowOptions(HWND game, const GameWindowOptions& options) {
    constexpr UINT noActivation = SWP_NOACTIVATE | SWP_NOZORDER | SWP_NOOWNERZORDER | SWP_NOSENDCHANGING;
    if (options.sspWindowed && options.style != GameWindowStyle::Default) {
        const bool wantsTitleBar = options.style == GameWindowStyle::Framed;
        if (HasGameTitleBar(game) != wantsTitleBar) {
            // SSP owns the window style across device resets. Its WndProc consumes Alt+F before game input.
            if (!SendMessageTimeoutW(game, WM_SYSKEYDOWN, 'F', 1 | (1L << 29), SMTO_ABORTIFHUNG, 500, nullptr) ||
                HasGameTitleBar(game) != wantsTitleBar)
                return false;
        }
    }
    if (options.position) {
        const DpiContext physical(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
        const auto position = *options.position;
        if (!MonitorFromPoint(position, MONITOR_DEFAULTTONULL))
            Note("The requested game window position is outside the connected displays. Keeping its starting position.");
        else if (!SetWindowPos(game, nullptr, position.x, position.y, 0, 0, noActivation | SWP_NOSIZE))
            return false;
    }
    if (options.sspWindowed || options.style == GameWindowStyle::Default)
        return true;

    const DpiContext gameDpi(GetWindowDpiAwarenessContext(game));
    const DWORD oldStyle = static_cast<DWORD>(GetWindowLongPtrW(game, GWL_STYLE));
    const DWORD frame = WS_CAPTION | WS_THICKFRAME;
    const DWORD style = options.style == GameWindowStyle::Framed ?
        (oldStyle & ~WS_THICKFRAME) | WS_CAPTION | WS_SYSMENU | WS_MINIMIZEBOX : oldStyle & ~frame;
    if (style == oldStyle)
        return true;
    RECT client{};
    if (!GetClientRect(game, &client) || IsRectEmpty(&client) ||
        !AdjustWindowRectExForDpi(&client, style, GetMenu(game) != nullptr,
            static_cast<DWORD>(GetWindowLongPtrW(game, GWL_EXSTYLE)), GetDpiForWindow(game)))
        return false;
    SetLastError(ERROR_SUCCESS);
    if (!SetWindowLongPtrW(game, GWL_STYLE, static_cast<LONG_PTR>(style)) && GetLastError() != ERROR_SUCCESS)
        return false;
    constexpr UINT frameFlags = noActivation | SWP_NOMOVE | SWP_FRAMECHANGED;
    if (SetWindowPos(game, nullptr, 0, 0, client.right - client.left, client.bottom - client.top, frameFlags))
        return true;
    SetWindowLongPtrW(game, GWL_STYLE, static_cast<LONG_PTR>(oldStyle));
    SetWindowPos(game, nullptr, 0, 0, 0, 0, frameFlags | SWP_NOSIZE);
    return false;
}

bool GameWindowMatches(HWND game, const GameWindowOptions& options) {
    if (options.style != GameWindowStyle::Default &&
        HasGameTitleBar(game) != (options.style == GameWindowStyle::Framed))
        return false;
    if (!options.position)
        return true;
    const DpiContext physical(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
    if (!MonitorFromPoint(*options.position, MONITOR_DEFAULTTONULL))
        return true;
    RECT actual{};
    return GetWindowRect(game, &actual) && actual.left == options.position->x && actual.top == options.position->y;
}

class CursorConfinement {
public:
    ~CursorConfinement() { Update(nullptr, false); }

    void Update(HWND game, bool enabled, bool allowOutside = false) {
        const bool focused = game && GetForegroundWindow() == game && !IsIconic(game);
        if (!focused && !owned_) {
            nextCheck_ = 0;
            return;
        }
        const auto now = GetTickCount64();
        if (focused && enabled == wasEnabled_ && now < nextCheck_)
            return;
        wasEnabled_ = enabled;
        nextCheck_ = focused ? now + 30 : 0;
        const DpiContext coordinates(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE);
        RECT current{};
        if (!GetClipCursor(&current))
            return;
        if (owned_ && !EqualRect(&current, &*owned_))
            owned_.reset();
        if (!focused) {
            Release();
            return;
        }

        RECT client{};
        if (!GetClientRect(game, &client)) {
            Release();
            return;
        }
        POINT topLeft{client.left, client.top}, bottomRight{client.right, client.bottom};
        if (!ClientToScreen(game, &topLeft) || !ClientToScreen(game, &bottomRight)) {
            Release();
            return;
        }
        client = {topLeft.x, topLeft.y, bottomRight.x, bottomRight.y};
        const LONG x = GetSystemMetrics(SM_XVIRTUALSCREEN), y = GetSystemMetrics(SM_YVIRTUALSCREEN);
        const RECT desktop{x, y, x + GetSystemMetrics(SM_CXVIRTUALSCREEN), y + GetSystemMetrics(SM_CYVIRTUALSCREEN)};
        RECT bounds{};
        if (!IntersectRect(&bounds, &client, &desktop)) {
            Release();
            return;
        }
        if (!enabled) {
            // SSP can set its own client-area clip when gameplay starts.
            RECT overlap{};
            const bool gameClip = !EqualRect(&current, &desktop) &&
                IntersectRect(&overlap, &bounds, &current) && EqualRect(&overlap, &current);
            if ((owned_ || (gameClip && GetForegroundWindow() == game)) && ClipCursor(nullptr))
                owned_.reset();
            return;
        }
        if (owned_ && EqualRect(&bounds, &*owned_))
            return;
        if (owned_) {
            Release();
        } else if (!EqualRect(&current, &desktop)) {
            RECT overlap{};
            if (!allowOutside || (IntersectRect(&overlap, &bounds, &current) && EqualRect(&overlap, &current)))
                return;
        }
        POINT cursor{};
        if ((allowOutside || (GetPhysicalCursorPos(&cursor) && PtInRect(&bounds, cursor))) &&
            GetForegroundWindow() == game && ClipCursor(&bounds))
            owned_ = bounds;
    }

private:
    void Release() {
        if (owned_ && ClipCursor(nullptr))
            owned_.reset();
    }

    std::optional<RECT> owned_;
    ULONGLONG nextCheck_ = 0;
    bool wasEnabled_ = false;
};

struct Timeline {
    struct Entry {
        jp::RecordedFrame sample;
        jp::WeaponTelemetry weapon;
        jp::ShotCadence cadence;
        std::uint32_t ammoSpent;
        std::size_t diagnosticIndex;
        std::uint64_t savedRetailClip;
    };

    std::deque<Entry> original, branch;
    std::optional<std::size_t> branchStart;
    bool branching = false;
    std::set<LONG> originalCheckpoints, alternateCheckpoints;
    SavedTimelinePoints originalSnapshots, alternateSnapshots;

    std::set<LONG>& Checkpoints() { return branching ? alternateCheckpoints : originalCheckpoints; }
    SavedTimelinePoints& Snapshots() { return branching ? alternateSnapshots : originalSnapshots; }
    const std::set<LONG>& Checkpoints(bool alternate) const {
        return alternate ? alternateCheckpoints : originalCheckpoints;
    }
    const SavedTimelinePoints& Snapshots(bool alternate) const {
        return alternate ? alternateSnapshots : originalSnapshots;
    }

    const Entry* FrameAt(std::size_t index, bool alternate) const {
        if (alternate && branchStart && index >= *branchStart) {
            const auto offset = index - *branchStart;
            return offset < branch.size() ? &branch[offset] : nullptr;
        }
        return index < original.size() ? &original[index] : nullptr;
    }

    const Entry* FrameAt(std::size_t index) const { return FrameAt(index, branching); }

    std::size_t FrameCount(bool alternate) const {
        return alternate && branchStart ? *branchStart + branch.size() : original.size();
    }
    bool SharedBoundary(LONG frame) const {
        return !branchStart || (frame >= 0 && static_cast<std::size_t>(frame) <= *branchStart);
    }

    std::uint64_t RetailClipAt(std::size_t cursor) const {
        const auto* entry = cursor ? FrameAt(cursor - 1) : nullptr;
        return entry ? entry->savedRetailClip : 0;
    }

    bool Record(std::size_t index, LONG cursor, const jp::ControlFrame& frame,
                jp::WeaponTelemetry weapon, jp::ShotCadence cadence, std::uint32_t ammoSpent,
                bool timedDialogueChanged) {
        if (index >= jp::authoringFrameLimit)
            return false;
        bool changed = false;
        if ((!branching || index < *branchStart) && index < original.size() &&
            (timedDialogueChanged || !original[index].sample.SameInput(frame))) {
            const auto frameNumber = static_cast<LONG>(index);
            const auto shared = static_cast<LONG>((std::min)(index, branchStart.value_or(index)));
            alternateCheckpoints.erase(alternateCheckpoints.upper_bound(shared), alternateCheckpoints.end());
            alternateCheckpoints.insert(originalCheckpoints.begin(), originalCheckpoints.upper_bound(frameNumber));
            alternateSnapshots.erase(alternateSnapshots.upper_bound(shared), alternateSnapshots.end());
            alternateSnapshots.insert(originalSnapshots.begin(), originalSnapshots.upper_bound(frameNumber));
            branchStart = index;
            branch.clear();
            branching = true;
            changed = true;
            std::printf("branch started at cursor=%ld; original frames=%zu\n", cursor, original.size());
        }
        if (branching && index >= *branchStart) {
            const auto offset = index - *branchStart;
            if (offset < branch.size() && (timedDialogueChanged || !branch[offset].sample.SameInput(frame))) {
                branch.erase(branch.begin() + offset, branch.end());
                alternateCheckpoints.erase(alternateCheckpoints.upper_bound(static_cast<LONG>(index)),
                                           alternateCheckpoints.end());
                alternateSnapshots.erase(alternateSnapshots.upper_bound(static_cast<LONG>(index)),
                                         alternateSnapshots.end());
                changed = true;
            }
            if (offset == branch.size()) {
                branch.push_back(Capture(index, frame, weapon, cadence, ammoSpent));
                std::printf("branch recorded cursor=%ld frames=%zu\n", cursor, branch.size());
            }
        } else if (!branching && index == original.size()) {
            original.push_back(Capture(index, frame, weapon, cadence, ammoSpent));
            std::printf("timeline recorded cursor=%ld frames=%zu\n", cursor, original.size());
        }
        std::fflush(stdout);
        return changed;
    }

    Entry Capture(std::size_t cursor, const jp::ControlFrame& frame, jp::WeaponTelemetry weapon = {},
                  jp::ShotCadence cadence = {}, std::uint32_t ammoSpent = 0) {
        constexpr std::size_t diagnosticsLimit = 2 * jp::captureLimit;
        if (diagnostics_.size() == diagnosticsLimit) {
            diagnostics_.pop_front();
            ++firstDiagnostic_;
        }
        const auto index = firstDiagnostic_ + diagnostics_.size();
        diagnostics_.push_back(frame.gameplayTrace);
        return {jp::RecordedFrame(frame), weapon, cadence, ammoSpent, index,
                frame.retail.savedClip ? frame.retail.savedClip : RetailClipAt(cursor)};
    }

    const jp::GameplayTrace* Diagnostics(const Entry& entry) const {
        return entry.diagnosticIndex < firstDiagnostic_ || entry.diagnosticIndex - firstDiagnostic_ >= diagnostics_.size() ?
            nullptr : &diagnostics_[entry.diagnosticIndex - firstDiagnostic_];
    }

private:
    std::deque<jp::GameplayTrace> diagnostics_;
    std::size_t firstDiagnostic_ = 0;
};

std::optional<LONG> ReadSeekTarget(const std::filesystem::path& path) {
    std::ifstream stream(path);
    std::array<char, 16> digits{};
    LONG frame = 0;
    if (!stream.getline(digits.data(), static_cast<std::streamsize>(digits.size())))
        return {};
    const auto length = stream.gcount() - !stream.eof(); // getline counts its newline when one was present.
    if (stream.peek() != std::char_traits<char>::eof())
        return {};
    const std::string_view line(digits.data(), static_cast<std::size_t>(length));
    const auto result = std::from_chars(line.data(), line.data() + line.size(), frame);
    if (result.ec != std::errc{} || result.ptr != line.data() + line.size() || frame < 0)
        return {};
    return frame;
}

constexpr unsigned SeekSlot(LONG target, const CheckpointFrames& frames, unsigned preferred) {
    unsigned nearest = 1;
    LONG nearestFrame = 0;
    for (unsigned i = 1; i < frames.size(); ++i) {
        if (frames[i] && *frames[i] <= target &&
            (*frames[i] > nearestFrame || (*frames[i] == nearestFrame && i + 1 == preferred))) {
            nearest = i + 1;
            nearestFrame = *frames[i];
        }
    }
    return nearest;
}

constexpr CheckpointFrames seekFixture{0, 400, 100, 400};
static_assert(SeekSlot(99, seekFixture, 1) == 1 && SeekSlot(399, seekFixture, 2) == 3 &&
              SeekSlot(400, seekFixture, 4) == 4 && SeekSlot(401, seekFixture, 3) == 2);

std::filesystem::path CheckpointPath(const std::filesystem::path& directory, unsigned slot) {
    wchar_t filename[16];
    swprintf_s(filename, L"slot%02u.sast", slot);
    return directory / L"savestates" / filename;
}

std::optional<jp::ControlBoundary> Parked(jp::Report& report) {
    if (jp::Read(report.command) != jp::Freeze || jp::Read(report.controlRestorePending) ||
        !jp::Read(report.controlParked))
        return {};
    const auto version = jp::Read(report.controlVersion);
    if (version & 1)
        return {};
    const auto boundary = report.controlBoundary;
    if (version != jp::Read(report.controlVersion) || jp::Read(report.controlRestorePending) ||
        !jp::Read(report.controlParked))
        return {};
    return boundary;
}

std::optional<jp::LiveTelemetry> ReadLiveTelemetry(jp::Report& report) {
    const auto version = jp::Read(report.liveTelemetryVersion);
    if (!version || (version & 1))
        return {};
    const auto sample = report.liveTelemetry;
    return version == jp::Read(report.liveTelemetryVersion) ? std::optional{sample} : std::nullopt;
}

bool AdvancedUpdates(const jp::ControlBoundary& from, const std::optional<jp::ControlBoundary>& to, LONG frames) {
    return to && to->cursor == from.cursor + frames && to->worldCalls == from.worldCalls + frames &&
           to->clockSamples == from.clockSamples + frames;
}

bool AdvancedFrames(const jp::ControlBoundary& from, const std::optional<jp::ControlBoundary>& to,
                    LONG frames, DWORD extraTicks = 0) {
    return AdvancedUpdates(from, to, frames) &&
           static_cast<DWORD>(to->timerFrame) - static_cast<DWORD>(from.timerFrame) ==
               static_cast<DWORD>(frames) + extraTicks;
}

void PrintPlaybackTimer(jp::Report& report, LONG firstFrame = 0) {
    const auto error = jp::Read(report.playbackError);
    if (error == jp::retailMovieTraceError) {
        const auto index = jp::Read(report.played);
        const auto print = [](const char* label, const jp::RetailMovieStep& step) {
            std::printf("%s mode=%u->%u frame=%lu ms=%lu delta=%u saved=%016llx opened=%016llx files=%u\n", label,
                step.modeBefore, step.modeAfter, static_cast<unsigned long>(step.endFrame),
                static_cast<unsigned long>(step.milliseconds), step.timerDelta, static_cast<unsigned long long>(step.savedClip),
                static_cast<unsigned long long>(step.openedClip), step.files);
        };
        std::printf("retail replay mismatch at movie frame %ld\n", firstFrame + index + 1);
        print("expected", report.inputs[index].retail);
        print("observed", report.playbackRetail[index]);
    }
    if (error == jp::clockTraceError) {
        const auto frame = jp::Read(report.played);
        const auto& actual = report.playbackTimers[frame];
        const auto& expected = report.clockTrace[frame];
        const auto index = actual.clockTraceMismatch - 1;
        const auto expectedSite = index < expected.count ? expected.calls[index].site : 0;
        const auto actualSite = index < actual.updates && index < jp::retailTimerCapacity ?
            actual.samples[index].site : 0;
        std::printf("clock trace mismatch movieFrame=%ld call=%lu expectedCount=%lu actualCount=%lu "
                    "expectedSite=%08lx actualSite=%08lx\n",
                    firstFrame + frame + 1, index + 1, expected.count, actual.updates, expectedSite, actualSite);
    } else if (error == 11) {
        const auto& mismatch = report.playbackTimerMismatch;
        std::printf("retail timer mismatch movieFrame=%ld timer=%lu->%lu observed=%lu\n",
                    firstFrame + jp::Read(report.played) + 1, mismatch.firstFrame, mismatch.lastFrame, mismatch.observedUpdates);
    } else if (report.playbackExtraTimerTicks) {
        std::printf("retail timer adjustment=%ld\n", std::bit_cast<LONG>(report.playbackExtraTimerTicks));
    }
}

void PrintPlaybackAudio(jp::Report& report, LONG firstFrame = 0) {
    const auto error = jp::Read(report.playbackError);
    const auto frame = jp::Read(report.played);
    if (error == jp::missionAudioTraceError)
        WriteMissionAudioStep(stdout, firstFrame + frame + 1, report.playbackMissionAudio[frame]);
    else if (error == jp::engineAudioTraceError)
        WriteEngineAudioStep(stdout, firstFrame + frame + 1, report.playbackEngineAudio[frame]);
}

void PrintGameplayDifference(LONG frame, const jp::GameplayTrace& expected, const jp::GameplayTrace& actual) {
    for (unsigned i = 0; i < jp::GameplayPhaseCount; ++i) {
        const auto mask = 1U << i;
        if (!(expected.captured & actual.captured & mask))
            continue;
        const auto& a = expected.states[i];
        const auto& b = actual.states[i];
        if (jp::GameplayDigest(a) == jp::GameplayDigest(b))
            continue;
        std::printf("gameplay first phase difference movieFrame=%ld phase=%s fields=", frame, jp::gameplayPhaseNames[i]);
        const auto field = [](bool different, const char* name) {
            if (different)
                std::printf("%s ", name);
        };
        field(a.timerFrame != b.timerFrame || a.gameMs != b.gameMs, "clock");
        field(a.populationBranch != b.populationBranch, "population");
        field(std::memcmp(a.matrix, b.matrix, sizeof a.matrix) != 0, "playerMatrix");
        field(a.vehicleModel != b.vehicleModel, "vehicleModel");
        field(std::memcmp(a.vehicleMatrix, b.vehicleMatrix, sizeof a.vehicleMatrix) != 0, "vehicleMatrix");
        field(std::memcmp(a.vehicleVelocity, b.vehicleVelocity, sizeof a.vehicleVelocity) != 0, "vehicleVelocity");
        field(std::bit_cast<std::uint32_t>(a.vehicleHealth) != std::bit_cast<std::uint32_t>(b.vehicleHealth),
              "vehicleHealth");
        std::putchar('\n');
        return;
    }
}

struct AutomobileDifference {
    LONG frame;
    unsigned phase;
    bool controls, suspension, wheelContact, pad;
};

std::optional<AutomobileDifference> CompareAutomobile(LONG frame, const jp::GameplayTrace& expected,
                                                     const jp::GameplayTrace& actual) {
    for (unsigned i = 0; i < jp::GameplayPhaseCount; ++i) {
        if (!(expected.captured & actual.captured & (1U << i)))
            continue;
        const auto& a = expected.states[i].automobile;
        const auto& b = actual.states[i].automobile;
        if (!a.valid || !b.valid)
            continue;
        const bool controls = std::memcmp(a.controls.data(), b.controls.data(), a.controls.size() * sizeof(float)) != 0;
        const bool suspension = std::memcmp(a.suspension.data(), b.suspension.data(), a.suspension.size() * sizeof(float)) != 0;
        const bool wheel = std::memcmp(a.wheelContact.data(), b.wheelContact.data(), a.wheelContact.size() * sizeof(float)) != 0;
        const auto index = a.steeringHistoryIndex;
        // Steering reads overwrite history slot zero before consuming it.
        const bool pad = a.steeringHistoryIndex != b.steeringHistoryIndex || a.padMode != b.padMode ||
            a.controlMask != b.controlMask || (index && index < a.steeringHistory.size() &&
                a.steeringHistory[index] != b.steeringHistory[index]);
        if (controls || suspension || wheel || pad)
            return AutomobileDifference{frame, i, controls, suspension, wheel, pad};
    }
    return {};
}

void PrintAutomobileDifference(const AutomobileDifference& difference) {
    std::printf("vehicle first phase difference movieFrame=%ld phase=%s controls=%u suspension=%u wheelContact=%u pad=%u\n",
                difference.frame, jp::gameplayPhaseNames[difference.phase], static_cast<unsigned>(difference.controls),
                static_cast<unsigned>(difference.suspension), static_cast<unsigned>(difference.wheelContact),
                static_cast<unsigned>(difference.pad));
}

void PrintPhysicsDifference(LONG frame, const jp::AutomobilePhysicsTrace& expected, const jp::AutomobilePhysicsTrace& actual) {
    if (!expected.captured || !actual.captured || expected.dropped || actual.dropped)
        return;
    const auto calls = (std::min)(expected.count, actual.count);
    for (unsigned i = 0; i < calls; ++i) {
        const auto& a = expected.calls[i];
        const auto& b = actual.calls[i];
        if (a.phase != b.phase || a.returnAddress != b.returnAddress) {
            std::printf("physics first difference movieFrame=%ld call=%u expectedReturn=%08lx replayReturn=%08lx\n",
                        frame, i + 1, a.returnAddress, b.returnAddress);
            return;
        }
        if (a.before != b.before || a.after != b.after) {
            std::printf("physics first difference movieFrame=%ld call=%u phase=%s side=%s\n",
                        frame, i + 1, jp::automobilePhysicsPhaseNames[static_cast<unsigned>(a.phase)],
                        a.before != b.before ? "before" : "after");
            return;
        }
    }
    if (expected.count != actual.count)
        std::printf("physics first difference movieFrame=%ld expectedCalls=%u replayCalls=%u\n",
                    frame, expected.count, actual.count);
}

void CompareRewindMissionScripts(const jp::Report& report, const Timeline& timeline, LONG firstFrame, LONG frames,
                                bool alternate) {
    if ((report.missionScriptHooks & 3) != 3) {
        std::printf("mission script trace unavailable hooks=%x\n", report.missionScriptHooks);
        return;
    }
    unsigned observed = 0, expired = 0;
    for (LONG i = 0; i < frames; ++i) {
        const auto* entry = timeline.FrameAt(static_cast<std::size_t>(firstFrame + i), alternate);
        const auto* diagnostics = entry ? timeline.Diagnostics(*entry) : nullptr;
        const auto& actual = report.playbackGameplay[i].scripts;
        expired += entry && !diagnostics;
        if (!diagnostics || !diagnostics->scripts.captured || !actual.captured)
            continue;
        const auto& expected = diagnostics->scripts;
        if (expected.dropped || actual.dropped) {
            std::printf("mission script comparison incomplete movieFrame=%ld\n", firstFrame + i + 1);
            return;
        }
        if (expected.count != actual.count || !std::equal(expected.ticks, expected.ticks + expected.count, actual.ticks)) {
            std::printf("mission script first difference movieFrame=%ld recordedTicks=%u replayTicks=%u\n",
                        firstFrame + i + 1, expected.count, actual.count);
            return;
        }
        observed += expected.count != 0;
    }
    std::printf("mission script comparison matchingActiveFrames=%u olderFrames=%u\n", observed, expired);
}

bool VerifyRewind(jp::Report& report, const Timeline& timeline, LONG firstFrame, LONG frames, bool alternate) {
    if (!jp::Read(report.playbackDone) || jp::Read(report.playbackError) ||
        jp::Read(report.played) != frames || jp::Read(report.verified) != frames)
        return false;
    if (report.traceMissionScripts)
        CompareRewindMissionScripts(report, timeline, firstFrame, frames, alternate);
    std::optional<AutomobileDifference> firstAutomobileDifference;
    for (LONG i = 0; i < frames; ++i) {
        const auto movieFrame = firstFrame + i + 1;
        const auto* entry = timeline.FrameAt(static_cast<std::size_t>(movieFrame - 1), alternate);
        if (!entry) {
            std::printf("rewind missing recording at movieFrame=%ld\n", movieFrame);
            return false;
        }
        const auto& expected = entry->sample;
        const auto* diagnostics = timeline.Diagnostics(*entry);
        const auto& actual = report.playerAfter[i];
        if (diagnostics && !firstAutomobileDifference)
            firstAutomobileDifference = CompareAutomobile(movieFrame, *diagnostics, report.playbackGameplay[i]);
        const auto& replay = report.inputs[i];
        const bool inputMatched = expected.input == replay.input && expected.keyboardEvents == replay.keyboardEvents &&
            expected.worldInput == replay.worldInput && expected.retail == report.playbackRetail[i];
        const auto gameplay = jp::GameplayDigest(actual);
        const bool rngAvailable = expected.rngValid && actual.afterIdle.rngValid;
        const bool rngMatched = rngAvailable && expected.rngSeed == actual.afterIdle.rngSeed;
        const bool budgetMatched = expected.budget.Matches(actual.budget);
        if (!inputMatched || expected.gameplay != gameplay || !rngMatched || !budgetMatched) {
            std::printf("rewind first difference movieFrame=%ld input=%s gameplay=%s rng=%s "
                        "expectedGameplay=%016llx replayGameplay=%016llx expectedRng=%08lx replayRng=%08lx budget=%s\n",
                        movieFrame, inputMatched ? "matched" : "differed",
                        expected.gameplay == gameplay ? "matched" : "differed",
                        rngAvailable ? (rngMatched ? "matched" : "differed") : "unavailable",
                        static_cast<unsigned long long>(expected.gameplay), static_cast<unsigned long long>(gameplay),
                        expected.rngSeed, actual.afterIdle.rngSeed, budgetMatched ? "matched" : "differed");
            if (diagnostics && expected.gameplay != gameplay)
                PrintGameplayDifference(movieFrame, *diagnostics, report.playbackGameplay[i]);
            if (firstAutomobileDifference)
                PrintAutomobileDifference(*firstAutomobileDifference);
            if (diagnostics)
                PrintPhysicsDifference(movieFrame, diagnostics->physics, report.playbackGameplay[i].physics);
            return false;
        }
    }
    return true;
}

bool PrepareRewindBatch(jp::Report& report, const Timeline& timeline, LONG firstFrame, LONG count,
                        unsigned rngTraceFrame, bool traceRngMismatch, bool alternate) {
    std::vector<jp::InputSample> inputs(static_cast<std::size_t>(count));
    bool timed = true, audio = true, engine = true;
    for (LONG i = 0; i < count; ++i) {
        const auto* entry = timeline.FrameAt(static_cast<std::size_t>(firstFrame + i), alternate);
        if (!entry) {
            std::printf("rewind missing recording at movieFrame=%ld\n", firstFrame + i + 1);
            return false;
        }
        const auto& sample = entry->sample;
        inputs[i].input = sample.input;
        inputs[i].keyboardEvents = sample.keyboardEvents;
        inputs[i].worldInput = sample.worldInput;
        inputs[i].retail = sample.retail;
        inputs[i].budget = sample.budget;
        if (traceRngMismatch)
            report.expectedRng[i] = {sample.rngSeed, sample.rngValid};
        report.clockTrace[i] = sample.clock;
        timed &= report.clockTrace[i].count != 0;
        report.missionAudioTrace[i] = sample.MissionAudio();
        audio &= sample.audioCaptured;
        report.engineAudioTrace[i] = sample.engineAudio;
        engine &= sample.engineAudio.Complete();
    }
    report.clockTraceFrames = timed ? count : 0;
    report.missionAudioTraceFrames = audio ? count : 0;
    report.engineAudioTraceFrames = engine ? count : 0;
    const auto first = static_cast<unsigned>(firstFrame);
    const auto rngFrame = rngTraceFrame > first && rngTraceFrame <= first + static_cast<unsigned>(count) ?
        rngTraceFrame - first : 0U;
    PreparePlayback(report, inputs, -1, rngFrame);
    report.traceFirstRngMismatch = traceRngMismatch;
    return true;
}

template<class Buffer>
unsigned long long Digest(const Buffer& bytes) {
    unsigned long long hash = 14695981039346656037ULL;
    for (const auto byte : bytes) {
        hash ^= byte;
        hash *= 1099511628211ULL;
    }
    return hash;
}

InputFingerprint FingerprintInput(const jp::InputStates& input) {
    return {Digest(input.keyboardOld), Digest(input.keyboardNew), Digest(input.mouseOld),
            Digest(input.mouseNew), Digest(input.controllerOld), Digest(input.controllerNew)};
}

void PrintBoundary(const char* label, const jp::ControlBoundary& boundary) {
    const auto& input = boundary.input;
    auto padValue = [](const auto& bytes, unsigned offset) {
        return static_cast<int>(static_cast<short>(bytes[offset] | (bytes[offset + 1] << 8)));
    };
    std::printf("%s cursor=%ld timer=%ld gameMs=%ld world=%ld clockSamples=%ld "
                "keyboard=%016llx/%016llx mouse=%016llx/%016llx pad=%016llx/%016llx "
                "stickX=%d/%d dpadLeft=%d/%d dpadRight=%d/%d throttle=%d/%d brake=%d/%d\n",
                label, boundary.cursor,
                boundary.timerFrame, boundary.milliseconds, boundary.worldCalls, boundary.clockSamples,
                Digest(input.keyboardOld), Digest(input.keyboardNew),
                Digest(input.mouseOld), Digest(input.mouseNew),
                Digest(input.controllerOld), Digest(input.controllerNew),
                padValue(input.controllerOld, 0), padValue(input.controllerNew, 0),
                padValue(input.controllerOld, 0x14), padValue(input.controllerNew, 0x14),
                padValue(input.controllerOld, 0x16), padValue(input.controllerNew, 0x16),
                padValue(input.controllerOld, 0x20), padValue(input.controllerNew, 0x20),
                padValue(input.controllerOld, 0x1C), padValue(input.controllerNew, 0x1C));
    std::fflush(stdout);
}

const char* MovementName(jp::MovementControl state) {
    switch (state) {
    case jp::MovementControl::Ready: return "ready";
    case jp::MovementControl::Locked: return "locked";
    case jp::MovementControl::Cutscene: return "cutscene";
    case jp::MovementControl::Limited: return "limited";
    default: return "unavailable";
    }
}

void PrintGameplayTelemetry(const jp::ControlBoundary& boundary, std::uint32_t ammoSpent, jp::ShotTiming timing = {}) {
    const auto& player = boundary.player;
    if (!player.valid)
        return;
    const auto& v = player.velocity;
    const auto& weapon = player.weapon;
    const auto pickup = jp::PickupPhases(static_cast<DWORD>(boundary.timerFrame));
    std::printf("telemetry cursor=%ld inVehicle=%u vehicleState=%u model=%u velocityValid=%u v=(%.5g,%.5g,%.5g) "
                "weapon=%u weaponState=%u loaded=%u total=%u reloadMs=%u ammoSpent=%u shotTracking=%u shotEstimateFrames=%u "
                "pickupPhase=%u nextPickupPhase=%u movement=%s controlMask=%04x\n",
                boundary.cursor,
                static_cast<unsigned>(player.inVehicle), static_cast<unsigned>(player.vehicleState),
                static_cast<unsigned>(player.vehicleModel), static_cast<unsigned>(player.velocityValid),
                v[0], v[1], v[2], static_cast<unsigned>(weapon.type), static_cast<unsigned>(weapon.state),
                weapon.loaded, weapon.total, weapon.reloadMs, ammoSpent, static_cast<unsigned>(timing.tracking),
                timing.nextFrames, pickup.current, pickup.next, MovementName(player.movement),
                static_cast<unsigned>(player.controlMask));
    std::fflush(stdout);
}

// One line per running script showing every command the VM executed in the frame
// that just finished, so WAIT 0 polling loops and skip branches are visible.
std::wstring FormatScriptCommands(jp::Report& report) {
    std::wstring out;
    if (!jp::Read(report.traceScriptCommands) || !jp::Read(report.scriptCommandListsUsed))
        return out;
    const auto used = static_cast<unsigned>(jp::Read(report.scriptCommandListsUsed));
    wchar_t buffer[64];
    for (unsigned i = 0; i < used && i < jp::scriptCommandLists; ++i) {
        const auto& list = report.scriptCommandList[i];
        if (!list.count)
            continue;
        swprintf_s(buffer, L"%hs n=%u", list.name, list.count);
        out += buffer;
        for (unsigned k = 0; k < list.count; ++k) {
            out += k % 3 == 0 ? L'\n' : L' ';
            swprintf_s(buffer, L"%04lX(%04X)", static_cast<unsigned long>(list.instruction[k]),
                       static_cast<unsigned>(list.opcode[k]));
            out += buffer;
        }
        out += L'\n';
    }
    InterlockedExchange(&report.scriptCommandListsUsed, 0);
    return out;
}

void PrintMemoryTelemetry(const jp::ControlBoundary& boundary) {
    const auto& memory = boundary.memory;
    if (!memory.available)
        return;
    const auto& phone = memory.phone;
    std::printf("memory cursor=%ld mission=%d missionValid=%u phoneState=%u phoneStartMs=%u phoneDelayMs=%u phoneFrames=%u",
        boundary.cursor, memory.missionFlag, static_cast<unsigned>(memory.missionFlagValid),
        static_cast<unsigned>(phone.state), phone.startMs, phone.delayMs, phone.remainingFrames);
    for (unsigned i = 0; i < memory.vehicles.size(); ++i) {
        const auto& car = memory.vehicles[i];
        const auto& dialogue = memory.dialogue[i];
        std::printf(" car%u=%08x/%u/%u/%u voice%u=%s/%u/%u/%u/%u", i + 1, car.pointer,
            static_cast<unsigned>(car.model), car.registeredMs, car.ageMs, i + 1,
            dialogue.name.data(), static_cast<unsigned>(dialogue.state), static_cast<unsigned>(dialogue.timed),
            static_cast<unsigned>(dialogue.estimate), dialogue.remainingFrames);
    }
    for (unsigned i = 0; i < memory.scriptCount; ++i) {
        const auto& script = memory.scripts[i];
        std::printf(" script=%s/+%05x/%04x/%u", script.name.data(), script.instruction,
            static_cast<unsigned>(script.opcode), script.waitMs);
    }
    std::putchar('\n');
    std::fflush(stdout);
}

bool SameTime(const jp::ControlBoundary& left, const jp::ControlBoundary& right) {
    return left.timerFrame == right.timerFrame && left.milliseconds == right.milliseconds;
}

std::optional<SlotFingerprint> FingerprintSlot(const std::filesystem::path& path) {
    // Hash a stable file. Release the handle before the provider's next hotkey.
    const auto file = CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                  OPEN_EXISTING, FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return {};
    BCRYPT_ALG_HANDLE algorithm = nullptr;
    BCRYPT_HASH_HANDLE hash = nullptr;
    SlotFingerprint digest{};
    bool ok = BCryptOpenAlgorithmProvider(&algorithm, BCRYPT_SHA256_ALGORITHM, nullptr, 0) >= 0 &&
              BCryptCreateHash(algorithm, &hash, nullptr, 0, nullptr, 0, 0) >= 0;
    std::array<BYTE, 64 * 1024> buffer;
    bool nonempty = false;
    while (ok) {
        DWORD size;
        ok = ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &size, nullptr) != 0;
        if (!ok || !size)
            break;
        nonempty = true;
        ok = BCryptHashData(hash, buffer.data(), size, 0) >= 0;
    }
    ok = ok && nonempty && BCryptFinishHash(hash, digest.data(), static_cast<ULONG>(digest.size()), 0) >= 0;
    if (hash)
        BCryptDestroyHash(hash);
    if (algorithm)
        BCryptCloseAlgorithmProvider(algorithm, 0);
    CloseHandle(file);
    if (!ok)
        return {};
    return digest;
}

template<class ReadArena>
void ReadCheckpointAssetWords(std::ifstream& file, std::uint64_t gpuOffset, std::uint64_t gpuSize,
                              const ReadArena& readArena, jp::ControlRestore& restore) {
    if (!gpuOffset || gpuSize < 8)
        return;
    file.seekg(0, std::ios::end);
    const auto fileSize = file.tellg();
    if (fileSize < 0 || gpuOffset > static_cast<std::uint64_t>(fileSize) ||
        gpuSize != static_cast<std::uint64_t>(fileSize) - gpuOffset)
        return;
    file.seekg(static_cast<std::streamoff>(gpuOffset), std::ios::beg);
    DWORD catalog[2];
    if (!file.read(reinterpret_cast<char*>(catalog), sizeof catalog) || catalog[0] != 0x38555047 ||
        catalog[1] > 1000000 || catalog[1] > (gpuSize - sizeof catalog) / 48)
        return;
    std::unordered_set<DWORD> graphics;
    graphics.reserve(catalog[1]);
    std::uint64_t remaining = gpuSize - sizeof catalog;
    for (DWORD i = 0; i < catalog[1]; ++i) {
        DWORD object[12];
        if (remaining < sizeof object || !file.read(reinterpret_cast<char*>(object), sizeof object) ||
            object[11] > remaining - sizeof object)
            return;
        graphics.insert(object[0]);
        file.seekg(object[11], std::ios::cur);
        remaining -= sizeof object + object[11];
    }
    // GPU8 also stores device state after its object records.
    if (!file || graphics.empty())
        return;

    const auto readGlobal = [&](DWORD address, void* dest, size_t count) {
        file.seekg(136 + address - 0x680000, std::ios::beg);
        const bool ok = static_cast<bool>(file.read(static_cast<char*>(dest), count));
        if (!ok)
            file.clear();
        return ok;
    };
    std::unordered_set<DWORD> visited;
    std::vector<DWORD> words;
    bool overflow = false;
    const auto scanArray = [&](DWORD ownerField, DWORD array, size_t length) {
        const DWORD alignment = (4 - (array & 3)) & 3;
        if (!array || length < alignment + 4 || overflow || visited.contains(array))
            return;
        words.resize((length - alignment) / 4);
        if (!readArena(array + alignment, reinterpret_cast<BYTE*>(words.data()), words.size() * 4))
            return;
        visited.insert(array);
        for (size_t i = 0; i < words.size(); ++i) {
            if (!graphics.contains(words[i]))
                continue;
            if (restore.assetWordCount == restore.assetWords.size()) {
                overflow = true;
                return;
            }
            restore.assetWords[restore.assetWordCount++] = {
                ownerField, array, array + alignment + static_cast<DWORD>(i * 4), words[i]};
        }
    };

    // Every CClumpModelInfo-derived record keeps its clump pointer at +0x28
    // (CBaseModelInfo is 0x28 bytes). Walking all model slots instead of only
    // ped records covers vehicle and object models too; the clump/atomic/geometry
    // checks below keep a wrong record from being followed.
    for (DWORD id = 0; id < 400; ++id) {
        DWORD model, clumpPointer, clump[3];
        if (!readGlobal(jp::modelInfoTable + id * 4, &model, sizeof model) ||
            model < 0x680000 || model > 0xA0E000 - 8 ||
            !readGlobal(model + 0x28, &clumpPointer, sizeof clumpPointer) ||
            clumpPointer < 0x30000000 ||
            !readArena(clumpPointer, reinterpret_cast<BYTE*>(clump), sizeof clump) || (clump[0] & 255) != 2)
            continue;
        const DWORD head = clumpPointer + 8;
        for (DWORD link = clump[2], count = 0; link >= 0x40 && link != head && count < 32; ++count) {
            DWORD atomic[17], geometry[24];
            if (!readArena(link - 0x40, reinterpret_cast<BYTE*>(atomic), sizeof atomic) ||
                (atomic[0] & 255) != 1 || atomic[15] != clumpPointer)
                break;
            link = atomic[16];
            if (!readArena(atomic[6], reinterpret_cast<BYTE*>(geometry), sizeof geometry) ||
                (geometry[0] & 255) != 8 || !geometry[5] || geometry[5] > 65535 ||
                !geometry[6] || geometry[6] > 16)
                continue;
            for (DWORD i = 0; i < geometry[6]; ++i) {
                const DWORD address = geometry[23] + i * 28;
                DWORD morph[7];
                if (!geometry[23] || !readArena(address, reinterpret_cast<BYTE*>(morph), sizeof morph) ||
                    morph[0] != atomic[6])
                    break;
                scanArray(address + 20, morph[5], geometry[5] * 12);
                scanArray(address + 24, morph[6], geometry[5] * 12);
            }
        }
    }

    // CColModel float data. Collision spheres are floats, so a coordinate whose
    // bits collide with a graphics address gets remapped and the shape collapses
    // onto the bounding sphere at the model centre. Bullets are tested against
    // those spheres, so a damaged model becomes immune to gunfire. Restore the
    // inline bounds and the sphere/box arrays from the snapshot like vertex data.
    for (DWORD id = 0; id < 400; ++id) {
        DWORD model;
        if (!readGlobal(jp::modelInfoTable + id * 4, &model, sizeof model) ||
            model < 0x680000 || model > 0xA0E000 - 0x48)
            continue;
        for (const DWORD field : {0x1Cu, 0x40u}) {  // m_pColModel, CPedModelInfo::m_pHitColModel
            DWORD colModel;
            if (!readGlobal(model + field, &colModel, sizeof colModel) || colModel < 0x30000000 ||
                visited.contains(colModel))
                continue;
            DWORD head[19];  // sizeof(CColModel) == 0x4C
            if (!readArena(colModel, reinterpret_cast<BYTE*>(head), sizeof head))
                continue;
            const DWORD counts = head[0x28 / 4];
            const DWORD sphereCount = counts & 0xFFFFu;
            const DWORD boxCount = (counts >> 16) & 0xFFFFu;
            const DWORD spheres = head[0x34 / 4];
            const DWORD boxes = head[0x3C / 4];
            scanArray(model + field, colModel, 0x28);
            if (sphereCount && sphereCount <= 32 && spheres >= 0x30000000)
                scanArray(colModel + 0x34, spheres, sphereCount * 0x10);
            if (boxCount && boxCount <= 8 && boxes >= 0x30000000)
                scanArray(colModel + 0x3C, boxes, boxCount * 0x18);
        }
    }

    // JP CAnimBlendHierarchy records start at 0x7F0D30. Inspect the known core
    // and streamed blocks, validating each sequence before reading its arrays.
    constexpr DWORD animTable = 0x7F0D30;
    for (DWORD i = 0; i < 512; ++i) {
        DWORD hierarchy[8];
        if (!readGlobal(animTable + i * 40, hierarchy, sizeof hierarchy))
            break;
        const DWORD count = hierarchy[7] & 0xffff;
        if (!hierarchy[0] || !hierarchy[6] || !count || count > 64)
            continue;
        for (DWORD j = 0; j < count; ++j) {
            const DWORD sequence = hierarchy[6] + j * 48;
            DWORD data[12];
            if (!readArena(sequence, reinterpret_cast<BYTE*>(data), sizeof data) || data[0] != 0x6810C0 ||
                (data[1] != 1 && data[1] != 3) || !data[8] || data[8] > 4096)
                continue;
            scanArray(sequence + 40, data[10], data[8] * (data[1] == 3 ? 32 : 20));
            scanArray(sequence + 44, data[11], data[8] * (data[1] == 3 ? 16 : 10));
        }
    }
    if (overflow)
        restore.assetWordCount = 0;
}

bool ReadCheckpointArena(std::ifstream& file, const std::array<DWORD, 34>& header,
                         jp::ControlRestore& restore, jp::FloatWordRestore& floatRestore) {
    constexpr DWORD pageSize = 4096;
    const auto arena = header[8], arenaSize = header[9], pages = header[10];
    if (!pages || pages > 65536 || arenaSize != pages * pageSize ||
        static_cast<std::uint64_t>(arena) + arenaSize > 0x100000000ULL)
        return false;
    const auto bitmapOffset = sizeof header + header[7] - header[6];
    std::vector<BYTE> bitmap((pages + 7) / 8);
    file.seekg(bitmapOffset, std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(bitmap.data()), bitmap.size()))
        return false;
    std::vector<std::streamoff> offsets(pages);
    std::streamoff offset = bitmapOffset + bitmap.size();
    DWORD present = 0;
    for (DWORD page = 0; page < pages; ++page) {
        if (!(bitmap[page / 8] & (1u << (page % 8))))
            continue;
        offsets[page] = offset;
        offset += pageSize;
        ++present;
    }
    const auto gpuOffset = static_cast<std::uint64_t>(header[22]) |
                           (static_cast<std::uint64_t>(header[23]) << 32);
    if (present != header[11] || (gpuOffset && static_cast<std::uint64_t>(offset) > gpuOffset))
        return false;
    const auto readArena = [&](DWORD address, BYTE* dest, size_t length) {
        if (address < arena || static_cast<std::uint64_t>(address - arena) + length > arenaSize)
            return false;
        auto relative = address - arena;
        while (length) {
            const auto page = relative / pageSize, within = relative % pageSize;
            const auto chunk = std::min<size_t>(length, pageSize - within);
            if (!offsets[page])
                return false;
            file.seekg(offsets[page] + within, std::ios::beg);
            if (!file.read(reinterpret_cast<char*>(dest), chunk))
                return false;
            dest += chunk;
            relative += static_cast<DWORD>(chunk);
            length -= chunk;
        }
        return true;
    };
    const auto readPool = [&](DWORD global, auto& flags) {
        file.seekg(sizeof header + global - header[6], std::ios::beg);
        if (!file.read(reinterpret_cast<char*>(&flags.pool), sizeof flags.pool))
            return false;
        DWORD pool[3];
        if (!readArena(flags.pool, reinterpret_cast<BYTE*>(pool), sizeof pool) ||
            pool[2] != flags.bytes.size())
            return false;
        flags.entries = pool[0];
        flags.flags = pool[1];
        return readArena(flags.flags, flags.bytes.data(), flags.bytes.size());
    };
    const bool gotFlags = readPool(jp::sectorNodePoolPointer, restore.sectorNodes) &&
                          readPool(jp::sectorEntryPoolPointer, restore.sectorEntries);
    if (!gotFlags) {
        restore.sectorNodes = {};
        restore.sectorEntries = {};
    }
    file.clear();
    const auto gpuSize = static_cast<std::uint64_t>(header[24]) |
                         (static_cast<std::uint64_t>(header[25]) << 32);
    ReadCheckpointAssetWords(file, gpuOffset, gpuSize, readArena, restore);
    // Scan the entity pools (building/dummy/object) for numeric words that collide
    // with the GPU catalog. The broad remap rewrites these at load, which misplaces
    // map objects. Record the clean (finite, small-float) snapshot words so the
    // frozen restore can undo the remap; already-tainted huge words are left to
    // match the archived snapshot.
    {
        file.clear();
        file.seekg(static_cast<std::streamoff>(gpuOffset), std::ios::beg);
        DWORD catalog[2];
        if (file.read(reinterpret_cast<char*>(catalog), sizeof catalog) &&
            catalog[0] == 0x38555047 && catalog[1] <= 1000000 &&
            catalog[1] <= (gpuSize - sizeof catalog) / 48) {
            std::unordered_set<DWORD> graphics;
            graphics.reserve(catalog[1]);
            std::uint64_t remaining = gpuSize - sizeof catalog;
            for (DWORD i = 0; i < catalog[1]; ++i) {
                DWORD object[12];
                if (remaining < sizeof object ||
                    !file.read(reinterpret_cast<char*>(object), sizeof object) ||
                    object[11] > remaining - sizeof object)
                    break;
                graphics.insert(object[0]);
                file.seekg(object[11], std::ios::cur);
                remaining -= sizeof object + object[11];
            }
            restore.entityWordCount = 0;
            restore.entityTaintedCount = 0;
            const auto readWord = [&](DWORD address, DWORD& value) {
                if (address < arena || static_cast<std::uint64_t>(address - arena) + 4 > arenaSize)
                    return false;
                const auto relative = address - arena;
                const auto page = relative / pageSize, within = relative % pageSize;
                if (!offsets[page]) { value = 0; return true; }  // unsaved page is zero
                file.clear();
                file.seekg(offsets[page] + within, std::ios::beg);
                return static_cast<bool>(file.read(reinterpret_cast<char*>(&value), sizeof value));
            };
            for (DWORD global : jp::entityPoolGlobals) {
                DWORD poolPtr = 0;
                file.clear();
                file.seekg(sizeof header + global - header[6], std::ios::beg);
                if (!file.read(reinterpret_cast<char*>(&poolPtr), sizeof poolPtr))
                    continue;
                DWORD pool[3];
                if (!readArena(poolPtr, reinterpret_cast<BYTE*>(pool), sizeof pool))
                    continue;
                const DWORD entries = pool[0], size = pool[2];
                if (!entries || !size || size > 100000)
                    continue;
                const DWORD bytes = static_cast<DWORD>((std::min)(
                    static_cast<size_t>(size) * 0x80, static_cast<size_t>(0x400000)));
                for (DWORD addr = entries; addr + 4 <= entries + bytes; addr += 4) {
                    DWORD word = 0;
                    if (!readWord(addr, word))
                        break;
                    if (!graphics.contains(word))
                        continue;
                    float value;
                    std::memcpy(&value, &word, sizeof value);
                    if (!std::isfinite(value) || std::fabs(value) >= 1.0e6f) {
                        // The snapshot itself already stores a graphics pointer
                        // here, so a previous load baked the damage in. Count it
                        // so repeated load/save cycles can be diagnosed.
                        ++restore.entityTaintedCount;
                        continue;
                    }
                    if (restore.entityWordCount == restore.entityWords.size()) {
                        restore.entityWordCount = 0;
                        break;
                    }
                    restore.entityWords[restore.entityWordCount++] = {addr, word};
                }
            }
            // Structural float restore: a word that is both a plausible game float
            // and a graphics-object address is rewritten by the provider's remap,
            // turning a coordinate into a pointer. Collect those sitting inside
            // float data so the frozen restore can put the snapshot float back
            // whenever the live word came out pointer-shaped.
            floatRestore.count = 0;
            {
                std::vector<DWORD> page(pageSize / sizeof(DWORD));
                const auto plausible = [](DWORD word) {
                    const auto value = std::bit_cast<float>(word);
                    return std::isfinite(value) && value != 0.0f && std::fabs(value) >= 1.0e-3f &&
                           std::fabs(value) < 1.0e5f;
                };
                for (DWORD p = 0; p < pages && floatRestore.count < jp::floatWordLimit; ++p) {
                    if (!offsets[p])
                        continue;
                    file.clear();
                    file.seekg(offsets[p], std::ios::beg);
                    if (!file.read(reinterpret_cast<char*>(page.data()), pageSize))
                        continue;
                    const auto words = pageSize / sizeof(DWORD);
                    for (DWORD i = 0; i < words && floatRestore.count < jp::floatWordLimit; ++i) {
                        const DWORD word = page[i];
                        if (word < 0x00400000 || word >= 0x60000000 || !graphics.contains(word) || !plausible(word))
                            continue;
                        unsigned total = 0, neighbours = 0;
                        for (int d = -8; d <= 8; ++d) {
                            if (!d)
                                continue;
                            const auto j = static_cast<long long>(i) + d;
                            if (j < 0 || j >= static_cast<long long>(words))
                                continue;
                            ++total;
                            neighbours += plausible(page[static_cast<std::size_t>(j)]) ? 1 : 0;
                        }
                        if (total < 8 || neighbours * 2 < total)
                            continue;
                        floatRestore.address[floatRestore.count] = arena + p * pageSize + i * sizeof(DWORD);
                        floatRestore.value[floatRestore.count] = word;
                        ++floatRestore.count;
                    }
                }
            }
            std::printf("checkpoint float words to restore candidates=%u\n", floatRestore.count);
            std::printf("checkpoint entity words to restore changed=%u tainted=%u\n",
                        restore.entityWordCount, restore.entityTaintedCount);
            std::fflush(stdout);
        }
    }
    return gotFlags;
}

bool ReadCheckpointTables(const std::filesystem::path& slot, const std::filesystem::path& startSlot,
                          jp::ControlRestore& restore, jp::FloatWordRestore& floatRestore) {
    // The documented SSS3 v5 JP layout starts its raw global image at byte 136.
    std::ifstream file(slot, std::ios::binary);
    std::array<DWORD, 34> header{};
    if (!file.read(reinterpret_cast<char*>(header.data()), sizeof header) ||
        header[0] != 0x33535353 || header[1] != 5 || header[2] != 2 || header[3] != jp::timestamp ||
        header[6] != 0x680000 || header[7] != 0xA0E000 || header[26] != 1)
        return false;
    auto& links = restore.pathConnections;
    static_assert(jp::pathConnections + sizeof links <= 0xA0E000);
    file.seekg(sizeof header + jp::pathConnections - header[6], std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(links.data()), sizeof links))
        return false;
    std::array<std::array<DWORD, jp::streamingInfoStride / sizeof(DWORD)>, jp::streamingInfoCount> streaming{};
    static_assert(jp::streamingInfoBase + sizeof streaming <= 0xA0E000);
    file.seekg(sizeof header + jp::streamingInfoBase - header[6], std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(streaming.data()), sizeof streaming))
        return false;
    for (unsigned i = 0; i < streaming.size(); ++i)
        restore.streamingInfoStates[i] = streaming[i][jp::streamingInfoStateOffset / sizeof(DWORD)];
    // A streaming state word whose low byte (m_loadState) is graphics-pointer-shaped
    // (>= 0x80) was overwritten by the broad remap and is already tainted in this
    // archived snapshot. Repair those entries from the take's start snapshot, which
    // is the verified clean donor, so the frozen restore does not re-apply the taint.
    if (std::ifstream start{startSlot, std::ios::binary}) {
        std::array<DWORD, 34> startHeader{};
        std::array<std::array<DWORD, jp::streamingInfoStride / sizeof(DWORD)>, jp::streamingInfoCount> startStreaming{};
        if (start.read(reinterpret_cast<char*>(startHeader.data()), sizeof startHeader) &&
            startHeader[0] == 0x33535353 && startHeader[1] == 5 &&
            startHeader[6] == 0x680000 && startHeader[7] == 0xA0E000) {
            start.seekg(sizeof startHeader + jp::streamingInfoBase - startHeader[6], std::ios::beg);
            if (start.read(reinterpret_cast<char*>(startStreaming.data()), sizeof startStreaming)) {
                unsigned repaired = 0;
                for (unsigned i = 0; i < streaming.size(); ++i) {
                    const auto state = restore.streamingInfoStates[i];
                    const auto loadByte = state & 0xFF;
                    const auto nextId = (state >> 16) & 0xFFFF;
                    // A remapped word is a graphics pointer: its low byte is usually
                    // >= 0x80, but it can land in the valid load-state range, so also
                    // treat an impossible list index (m_nextID) as taint.
                    const bool tainted = loadByte >= 0x80 ||
                                         (nextId != 0xFFFF && nextId >= jp::streamingInfoCount);
                    if (tainted) {
                        const auto donor = startStreaming[i][jp::streamingInfoStateOffset / sizeof(DWORD)];
                        const auto donorLoad = donor & 0xFF;
                        const auto donorNext = (donor >> 16) & 0xFFFF;
                        if (donorLoad < 0x80 && (donorNext == 0xFFFF || donorNext < jp::streamingInfoCount)) {
                            restore.streamingInfoStates[i] = donor;
                            ++repaired;
                        }
                    }
                }
                std::printf("checkpoint streaming states repaired from start snapshot changed=%u\n", repaired);
                std::fflush(stdout);
            }
        }
    }
    std::array<std::array<WORD, jp::pathNodeStride / sizeof(WORD)>, jp::pathNodeCount> nodes{};
    static_assert(jp::pathNodeTable + sizeof nodes <= 0xA0E000);
    file.seekg(sizeof header + jp::pathNodeTable - header[6], std::ios::beg);
    if (!file.read(reinterpret_cast<char*>(nodes.data()), sizeof nodes))
        return false;
    for (unsigned i = 0; i < nodes.size(); ++i)
        restore.pathNodeFirstLinks[i] = nodes[i][jp::pathNodeFirstLinkOffset / sizeof(WORD)];
    auto& transmission = restore.transmissionWords;
    static_assert(jp::transmissionArrayBase + (jp::transmissionArrayCount - 1) * jp::transmissionArrayStride +
                      jp::transmissionStaticWordCount * sizeof(DWORD) <= 0xA0E000);
    for (unsigned v = 0; v < transmission.size(); ++v) {
        file.seekg(sizeof header + jp::transmissionArrayBase + v * jp::transmissionArrayStride - header[6],
                   std::ios::beg);
        if (!file.read(reinterpret_cast<char*>(transmission[v].data()), sizeof transmission[v]))
            return false;
    }
    // The transmission static floats are identical in every snapshot of a session.
    // Repair any already-tainted gear value (60,301+ PCJ600 thresholds, or the
    // shared-gear vehicles) from the start snapshot, the verified clean donor.
    if (std::ifstream start{startSlot, std::ios::binary}) {
        std::array<DWORD, 34> startHeader{};
        if (start.read(reinterpret_cast<char*>(startHeader.data()), sizeof startHeader) &&
            startHeader[0] == 0x33535353 && startHeader[1] == 5 &&
            startHeader[6] == 0x680000 && startHeader[7] == 0xA0E000) {
            unsigned repaired = 0;
            for (unsigned v = 0; v < transmission.size(); ++v) {
                std::array<DWORD, jp::transmissionStaticWordCount> donor{};
                start.seekg(sizeof startHeader + jp::transmissionArrayBase + v * jp::transmissionArrayStride -
                                startHeader[6], std::ios::beg);
                if (!start.read(reinterpret_cast<char*>(donor.data()), sizeof donor))
                    break;
                for (unsigned i = 0; i < donor.size(); ++i)
                    if (transmission[v][i] != donor[i]) {
                        transmission[v][i] = donor[i];
                        ++repaired;
                    }
            }
            std::printf("checkpoint transmission data repaired from start snapshot changed=%u\n", repaired);
            std::fflush(stdout);
        }
    }
    ReadCheckpointArena(file, header, restore, floatRestore);
    return true;
}

void WriteFingerprint(std::FILE* output, const SlotFingerprint& slot) {
    for (auto byte : slot)
        std::fprintf(output, "%02x", static_cast<unsigned>(byte));
}

bool WriteCheckpoint(const std::filesystem::path& path, const Checkpoint& checkpoint, bool timelinePoint = false) {
    auto temporary = path;
    temporary += L".tmp";
    std::FILE* file;
    if (_wfopen_s(&file, temporary.c_str(), L"wb"))
        return false;
    const auto& saved = checkpoint.boundary;
    std::fputs(timelinePoint ? "VCTASC03 " : saved.cdLastSectorValid ? "VCTASC02 " : "VCTASC01 ", file);
    WriteFingerprint(file, checkpoint.slot);
    std::fprintf(file, " %ld %ld %ld %lu %08lx", saved.cursor, saved.timerFrame,
                 saved.milliseconds, saved.clockRemainder, *checkpoint.rngSeed);
    for (const auto digest : FingerprintInput(saved.input))
        std::fprintf(file, " %016llx", digest);
    if (saved.cdLastSectorValid)
        std::fprintf(file, " %08lx", saved.cdLastSector);
    if (timelinePoint) {
        std::fprintf(file, " %016llx", static_cast<unsigned long long>(saved.gameplayDigest));
        for (const auto& dialogue : saved.dialogue)
            std::fprintf(file, " %lu %lu %u", dialogue.finishAfter, dialogue.startedAt,
                         static_cast<unsigned>(dialogue.started));
    }
    std::fputc('\n', file);
    const bool written = !std::ferror(file);
    if (std::fclose(file) == 0 && written && MoveFileExW(temporary.c_str(), path.c_str(),
                                            MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(temporary.c_str());
    return false;
}

template<class Number>
bool ReadHex(std::string_view text, Number& value) {
    const auto end = text.data() + text.size();
    const auto parsed = std::from_chars(text.data(), end, value, 16);
    return parsed.ec == std::errc{} && parsed.ptr == end;
}

bool ReadDigest(std::string_view text, tas::Digest& digest) {
    if (text.size() != digest.size() * 2)
        return false;
    for (std::size_t i = 0; i < digest.size(); ++i) {
        if (!ReadHex(text.substr(i * 2, 2), digest[i]))
            return false;
    }
    return true;
}

std::set<LONG> ReadTimelineCheckpoints(const std::filesystem::path& directory, std::size_t length) {
    const auto path = directory / L"timeline-checkpoints-import.v1";
    std::error_code error;
    if (!std::filesystem::is_regular_file(path, error))
        return {};
    std::ifstream input(path);
    std::string version, movieHash;
    tas::Digest digest;
    if (std::filesystem::file_size(path, error) > jp::authoringFrameLimit * 8ULL + 96 || error ||
        !(input >> version >> movieHash) || version != "VCTASJP-POINTS1" || !ReadDigest(movieHash, digest) ||
        FingerprintSlot(directory / L"movie-input.vctas") != digest)
        return {};
    std::set<LONG> result;
    for (std::string token; input >> token;) {
        LONG frame;
        const auto end = token.data() + token.size();
        const auto parsed = std::from_chars(token.data(), end, frame);
        if (parsed.ec != std::errc{} || parsed.ptr != end || frame <= 0 ||
            frame > static_cast<LONG>(jp::authoringFrameLimit))
            return {};
        if (static_cast<std::size_t>(frame) <= length)
            result.insert(frame);
    }
    if (!input.eof() || input.bad())
        return {};
    return result;
}

std::optional<Checkpoint> ReadCheckpoint(const std::filesystem::path& path) {
    std::error_code error;
    if (std::filesystem::file_size(path, error) > 512 || error)
        return {};
    std::ifstream file(path);
    Checkpoint checkpoint{};
    auto& boundary = checkpoint.boundary;
    std::string version, slot, seed, field;
    LONG remainder;
    if (!(file >> version >> slot >> boundary.cursor >> boundary.timerFrame >> boundary.milliseconds >>
          remainder >> seed) || (version != "VCTASC01" && version != "VCTASC02" && version != "VCTASC03") ||
        seed.size() != 8 || !ReadDigest(slot, checkpoint.slot) ||
        boundary.cursor < 0 || boundary.timerFrame < 0 || boundary.milliseconds < 0 ||
        remainder < 0 || remainder >= 30 || !ReadHex(seed, boundary.rngSeed))
        return {};
    InputFingerprint input;
    for (auto& digest : input) {
        if (!(file >> field) || field.size() != 16 || !ReadHex(field, digest))
            return {};
    }
    if (version != "VCTASC01") {
        if (!(file >> field) || field.size() != 8 || !ReadHex(field, boundary.cdLastSector))
            return {};
        boundary.cdLastSectorValid = true;
    }
    if (version == "VCTASC03") {
        if (!(file >> field) || field.size() != 16 || !ReadHex(field, boundary.gameplayDigest))
            return {};
        boundary.gameplayDigestValid = true;
        for (auto& dialogue : boundary.dialogue) {
            unsigned started;
            if (!(file >> dialogue.finishAfter >> dialogue.startedAt >> started) || started > 1)
                return {};
            dialogue.started = started != 0;
        }
    }
    if (file >> field || !file.eof() || file.bad())
        return {};
    boundary.clockRemainder = static_cast<DWORD>(remainder);
    boundary.rngValid = 1;
    checkpoint.rngSeed = boundary.rngSeed;
    checkpoint.importedInput = input;
    return checkpoint;
}

std::filesystem::path TimelineSnapshotPath(const std::filesystem::path& directory, const SlotFingerprint& hash) {
    constexpr wchar_t hex[] = L"0123456789abcdef";
    std::wstring name;
    for (const auto byte : hash) {
        name += hex[byte >> 4];
        name += hex[byte & 15];
    }
    return directory / L"checkpoint-snapshots" / (name + L".sast");
}

std::filesystem::path TimelineMetadataPath(const std::filesystem::path& directory, const SlotFingerprint& hash) {
    auto path = TimelineSnapshotPath(directory, hash);
    path.replace_extension(L".v1");
    return path;
}

bool CopyCheckpointFile(const std::filesystem::path& from, const std::filesystem::path& to) {
    auto temporary = to;
    temporary += L".tmp";
    if (CopyFileW(from.c_str(), temporary.c_str(), FALSE) &&
        MoveFileExW(temporary.c_str(), to.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        return true;
    DeleteFileW(temporary.c_str());
    return false;
}

bool ArchiveTimelineCheckpoint(const std::filesystem::path& directory, unsigned slot, const Checkpoint& point) {
    const auto snapshot = TimelineSnapshotPath(directory, point.slot);
    std::error_code error;
    std::filesystem::create_directories(snapshot.parent_path(), error);
    return !error && CopyCheckpointFile(CheckpointPath(directory, slot), snapshot) &&
        WriteCheckpoint(TimelineMetadataPath(directory, point.slot), point, true);
}

SavedTimelinePoints ReadTimelineSnapshots(const std::filesystem::path& directory, LONG length) {
    const auto path = directory / L"timeline-snapshots-import.v1";
    std::error_code error;
    if (std::filesystem::file_size(path, error) > jp::authoringFrameLimit * 74ULL + 96 || error)
        return {};
    std::ifstream input(path);
    std::string version, text;
    SlotFingerprint digest{};
    if (!(input >> version >> text) || version != "VCTASJP-SNAPSHOTS1" || !ReadDigest(text, digest) ||
        FingerprintSlot(directory / L"movie-input.vctas") != digest)
        return {};
    SavedTimelinePoints points;
    for (LONG frame; input >> frame;) {
        if (!(input >> text) || !ReadDigest(text, digest) || frame <= 0 || frame > length ||
            !points.emplace(frame, digest).second)
            return {};
    }
    return input.eof() && !input.bad() ? points : SavedTimelinePoints{};
}

std::optional<Checkpoint> ReadTimelineSnapshot(const std::filesystem::path& directory, LONG frame,
                                                const SlotFingerprint& hash, LONG startCursor) {
    const auto point = ReadCheckpoint(TimelineMetadataPath(directory, hash));
    if (!point || point->slot != hash || point->boundary.cursor < startCursor ||
        point->boundary.cursor - startCursor != frame || !point->boundary.gameplayDigestValid ||
        !point->boundary.cdLastSectorValid || FingerprintSlot(TimelineSnapshotPath(directory, hash)) != hash)
        return {};
    return point;
}

tas::Settings ReadMovieSettings(const std::filesystem::path& path) {
    std::ifstream file(path);
    tas::Settings settings{};
    std::string tag, executable, configuration;
    if (!(file >> tag >> executable >> configuration) || tag != "VCTASJP1" ||
        !ReadDigest(executable, settings.executable) || !ReadDigest(configuration, settings.configuration) ||
        (file >> tag) || !file.eof() || file.bad())
        throw std::runtime_error("Invalid staged JP movie settings");
    settings.adapterSchema = jp::movieSchema;
    return settings;
}

struct DraftOptions {
    unsigned previewFrame;
    tas::Digest sourceConfiguration;
};

DraftOptions ReadDraftOptions(const std::filesystem::path& path) {
    std::ifstream file(path);
    DraftOptions options{};
    std::string tag, configuration;
    if (!(file >> tag >> options.previewFrame >> configuration) || tag != "VCTASJD1" ||
        !ReadDigest(configuration, options.sourceConfiguration) || (file >> tag) || !file.eof() || file.bad())
        throw std::runtime_error("Invalid JP draft replay options");
    return options;
}

void DecodeMovieFrames(std::span<const tas::Frame> frames, std::uint32_t schema,
                       std::span<jp::InputSample> inputs, jp::Report* report) {
    for (std::size_t i = 0; i < frames.size(); ++i) {
        if (!jp::DecodeMovieInput(frames[i], inputs[i], schema, report ? &report->clockTrace[i] : nullptr,
                                  report ? &report->missionAudioTrace[i] : nullptr,
                                  report ? &report->engineAudioTrace[i] : nullptr))
            throw std::runtime_error("Movie contains invalid JP gameplay input, clock or audio samples");
    }
}

void SetMovieTraceCounts(jp::Report& report, std::uint32_t schema, LONG count) {
    report.clockTraceFrames = jp::HasRecordedClock(schema) ? count : 0;
    report.missionAudioTraceFrames = jp::HasMissionAudio(schema) ? count : 0;
    report.engineAudioTraceFrames = jp::HasEngineAudio(schema) ? count : 0;
}

tas::Movie LoadMovie(const std::filesystem::path& path, tas::Settings expected,
                    std::vector<jp::InputSample>& trace, const std::optional<DraftOptions>& draft,
                    jp::Report& report, bool batched, unsigned boundedPreview) {
    if (std::filesystem::file_size(path) > jp::movieFileLimit)
        throw std::runtime_error("Movie exceeds the JP controller file limit");
    std::ifstream file(path, std::ios::binary);
    auto movie = tas::ReadMovie(file);
    if (draft) {
        expected.configuration = draft->sourceConfiguration;
        expected.adapterSchema = jp::draftMovieSchema;
    } else if (jp::BaseMovieSchema(movie.settings.adapterSchema) == jp::keyboardMovieSchema ||
               jp::HasRecordedClock(movie.settings.adapterSchema)) {
        expected.adapterSchema = movie.settings.adapterSchema;
    }
    if (movie.settings != expected || movie.frames.empty())
        throw std::runtime_error("Movie does not match the executable, settings, checkpoint, or JP input schema");
    std::size_t singlePassFrames = movie.frames.size();
    if (!batched && singlePassFrames > jp::captureLimit) {
        if (!boundedPreview)
            throw std::runtime_error("Movies over 1000 frames require -BatchFrames for ordinary playback.");
        singlePassFrames = boundedPreview;
    }
    if (jp::HasMissionAudio(expected.adapterSchema) && report.missionAudioHooks != jp::missionAudioAllHooks)
        throw std::runtime_error("Mission audio playback requires all JP script audio hooks.");
    if (jp::HasEngineAudio(expected.adapterSchema) && !report.engineAudioHook)
        throw std::runtime_error("Engine audio playback requires the JP channel-status hook.");
    if (jp::HasPopulationBudget(expected.adapterSchema) && !report.populationBudgetHooks)
        throw std::runtime_error("Population budget playback requires the JP workload timer hooks.");
    if (jp::HasWorldInput(expected.adapterSchema) && jp::Read(report.cutsceneHookMask) != 3)
        throw std::runtime_error("Recorded input transitions require the JP cutscene skip observer.");
    if (batched) {
        jp::InputSample sample{};
        for (const auto& frame : movie.frames) {
            if (!jp::DecodeMovieInput(frame, sample, expected.adapterSchema))
                throw std::runtime_error("Movie contains invalid JP gameplay input, clock or audio samples");
        }
    } else {
        trace.resize(singlePassFrames);
        DecodeMovieFrames(std::span(movie.frames).first(singlePassFrames), expected.adapterSchema, trace, &report);
        SetMovieTraceCounts(report, expected.adapterSchema, static_cast<LONG>(trace.size()));
    }
    return movie;
}

void PrepareMovieBatch(jp::Report& report, const tas::Movie& movie, std::span<jp::InputSample> inputs,
                       std::size_t firstFrame) {
    const auto schema = movie.settings.adapterSchema;
    DecodeMovieFrames(std::span(movie.frames).subspan(firstFrame, inputs.size()), schema, inputs, &report);
    SetMovieTraceCounts(report, schema, static_cast<LONG>(inputs.size()));
    PreparePlayback(report, inputs, -1);
}

void LoadClockTrace(const std::filesystem::path& path, tas::Movie& reference, jp::Report& report) {
    if (std::filesystem::file_size(path) > 8 * 1024 * 1024)
        throw std::runtime_error("Clock trace exceeds the JP controller file limit");
    std::ifstream file(path);
    const auto frames = reference.frames.size();
    std::string line;
    unsigned long pass;
    char slotText[65]{};
    tas::Digest slot;
    const auto invalid = [] { throw std::runtime_error("Clock trace needs the matching slot and a complete timed drive log"); };
    if (!std::getline(file, line) ||
        sscanf_s(line.c_str(), "drive pass=%lu mode=restore slotSha256=%64s", &pass,
                 slotText, static_cast<unsigned>(std::size(slotText))) != 2 ||
        !ReadDigest(slotText, slot) || slot != reference.settings.snapshot)
        invalid();
    const auto count = std::to_string(frames);
    if (!std::getline(file, line) ||
        line != "playback frames=" + count + " verified=" + count + " expected=" + count + " error=0" ||
        !std::getline(file, line) || !line.starts_with("initial -1 "))
        invalid();

    for (std::size_t i = 0; i < frames; ++i) {
        const auto framePrefix = "frame " + std::to_string(i) + " ";
        std::uint64_t gameplay{};
        DWORD seed{};
        if (!std::getline(file, line) || !line.starts_with(framePrefix))
            invalid();
        const auto rng = line.find(" rngPost=");
        if (line.size() <= framePrefix.size() + 16 || line[framePrefix.size() + 16] != ' ' ||
            !ReadHex(std::string_view(line).substr(framePrefix.size(), 16), gameplay) ||
            rng == std::string::npos || line.size() <= rng + 17 || line[rng + 17] != ' ' ||
            !ReadHex(std::string_view(line).substr(rng + 9, 8), seed))
            invalid();
        reference.frames[i].gameplay = jp::MovieFrameDigest(gameplay, seed, true);

        if (!std::getline(file, line) || !ReadRetailClockFrame(file, line, static_cast<DWORD>(i + 1), report.clockTrace[i]))
            invalid();
    }
    if (!std::getline(file, line) || !line.starts_with("vehicle frames=") || std::getline(file, line) || file.bad())
        invalid();
    report.clockTraceFrames = static_cast<LONG>(frames);
}

void ExportTimeline(const std::filesystem::path& directory, const Timeline& timeline, tas::Settings settings,
                    const Checkpoint& checkpoint, std::optional<bool> take) {
    settings.snapshot = checkpoint.slot;
    const auto write = [&](const char* file, std::size_t prefix, bool alternate) {
        const auto count = prefix + (alternate ? timeline.branch.size() : 0);
        const auto sampleAt = [&](std::size_t i) -> const jp::RecordedFrame& {
            return (i < prefix ? timeline.original[i] : timeline.branch[i - prefix]).sample;
        };
        bool timed = true, audio = true, engine = true, worldInput = false, retail = false, populationBudget = false;
        for (std::size_t i = 0; i < count; ++i) {
            const auto& sample = sampleAt(i);
            timed &= sample.clock.count != 0;
            audio &= sample.audioCaptured;
            engine &= sample.engineAudio.Complete();
            worldInput |= sample.worldInput.recorded;
            retail |= sample.retail.Active();
            populationBudget |= sample.budget != jp::PopulationBudget{};
        }
        audio &= timed;
        engine &= audio;
        settings.adapterSchema = engine ? jp::engineAudioMovieSchema : audio ? jp::missionAudioMovieSchema :
            timed ? jp::timedMovieSchema : jp::keyboardMovieSchema;
        if (worldInput)
            settings.adapterSchema |= jp::worldInputSchemaFlag;
        if (timed && populationBudget)
            settings.adapterSchema |= jp::populationBudgetSchemaFlag;
        if (retail) {
            if (!timed)
                throw std::runtime_error("Retail replay requires a clock trace for every movie frame.");
            settings.adapterSchema |= jp::retailMovieSchemaFlag;
        }
        jp::WriteMovieAtomically(directory / file, [&](std::ostream& output) {
            tas::MovieWriter writer(output, settings, alternate ? 1U : 0U, count);
            for (std::size_t i = 0; i < count; ++i)
                writer.WriteFrame(jp::EncodeMovieFrame(sampleAt(i), settings.adapterSchema));
            writer.Finish();
        });
        const auto& markers = alternate ? timeline.alternateCheckpoints : timeline.originalCheckpoints;
        if (!markers.empty()) {
            const auto hash = FingerprintSlot(directory / file);
            if (!hash)
                throw std::runtime_error("Could not fingerprint the exported take for its checkpoints");
            auto markerPath = directory / file;
            markerPath += L".checkpoints.v1";
            jp::WriteMovieAtomically(markerPath, [&](std::ostream& output) {
                constexpr char hex[] = "0123456789abcdef";
                output << "VCTASJP-POINTS1 ";
                for (const auto byte : *hash)
                    output << hex[byte >> 4] << hex[byte & 15];
                output << '\n';
                for (const auto frame : markers)
                    if (frame <= static_cast<LONG>(count))
                        output << frame << '\n';
            });
            const auto& snapshots = alternate ? timeline.alternateSnapshots : timeline.originalSnapshots;
            auto indexPath = directory / file;
            indexPath += L".snapshots.v1";
            if (!snapshots.empty()) {
                jp::WriteMovieAtomically(indexPath, [&](std::ostream& output) {
                    constexpr char hex[] = "0123456789abcdef";
                    const auto writeDigest = [&](const SlotFingerprint& digest) {
                        for (const auto byte : digest)
                            output << hex[byte >> 4] << hex[byte & 15];
                    };
                    output << "VCTASJP-SNAPSHOTS1 ";
                    writeDigest(*hash);
                    output << '\n';
                    for (const auto& [frame, digest] : snapshots) {
                        if (frame > static_cast<LONG>(count) || !markers.contains(frame))
                            continue;
                        output << frame << ' ';
                        writeDigest(digest);
                        output << '\n';
                    }
                });
            }
        }
        std::printf("movie saved file=%s frames=%zu clock=%s audio=%s engine=%s", file, count,
                    timed ? "recorded" : "unavailable", audio ? "recorded" : "unavailable",
                    engine ? "recorded" : "unavailable");
        if (alternate)
            std::printf(" branchAt=%zu", prefix);
        std::putchar('\n');
    };
    if (!take.value_or(false))
        write("movie.vctas", timeline.original.size(), false);
    if (take.value_or(true) && timeline.branchStart && !timeline.branch.empty())
        write("branch.vctas", *timeline.branchStart, true);
}

tas::Movie CaptureDriveMovie(const jp::Report& report, const tas::Settings& settings, std::size_t frames) {
    tas::Movie movie{settings, 0, {}};
    movie.frames.reserve(frames);
    const bool timed = jp::HasRecordedClock(settings.adapterSchema);
    const bool audio = jp::HasMissionAudio(settings.adapterSchema);
    const bool engine = jp::HasEngineAudio(settings.adapterSchema);
    const bool worldInput = jp::HasWorldInput(settings.adapterSchema);
    for (std::size_t i = 0; i < frames; ++i) {
        const auto& state = report.playerAfter[i];
        const auto& sample = report.inputs[i];
        // Mixed old/new retakes keep unknown samples unknown when verifying a movie.
        const auto budget = jp::HasPopulationBudget(settings.adapterSchema) ? jp::PopulationBudget{
            sample.budget.streaming ? state.budget.streaming : BYTE{},
            sample.budget.population ? state.budget.population : BYTE{}} : jp::PopulationBudget{};
        const auto digest = jp::MovieFrameDigest(jp::GameplayDigest(state), state.afterIdle.rngSeed,
                                                 state.afterIdle.rngValid != 0, budget);
        const auto clock = timed ? jp::CapturedClock(report.playbackTimers[i]) : jp::RetailClockFrame{};
        movie.frames.push_back(jp::EncodeMovieFrame(sample.input, digest, sample.keyboardEvents, timed ? &clock : nullptr,
                                                   audio ? &report.playbackMissionAudio[i] : nullptr,
                                                   engine ? &report.playbackEngineAudio[i] : nullptr,
                                                   worldInput ? &sample.worldInput : nullptr,
                                                   jp::HasRetailReplay(settings.adapterSchema) ? &report.playbackRetail[i] : nullptr));
    }
    return movie;
}

bool VerifyMovie(const jp::Report& report, const tas::Movie& expected, const char* label = "movie verification") {
    // The world hook verified that these exact old/new buffers reached every update.
    const auto actual = CaptureDriveMovie(report, expected.settings, expected.frames.size());
    std::ostringstream comparison;
    const bool matches = tas::Compare(comparison, expected, actual);
    std::printf("%s: %s", label, comparison.str().c_str());
    return matches;
}

bool AppendRetakePrefix(Timeline& timeline, const jp::Report& report, LONG frames) {
    for (LONG i = 0; i < frames; ++i) {
        const auto& state = report.playerAfter[i];
        jp::ControlFrame sample{};
        sample.input = report.inputs[i].input;
        sample.keyboardEvents = report.inputs[i].keyboardEvents;
        sample.worldInput = report.inputs[i].worldInput;
        sample.retail = report.playbackRetail[i];
        sample.budget = report.inputs[i].budget;
        sample.gameplay = jp::GameplayDigest(state);
        sample.rngSeed = state.afterIdle.rngSeed;
        sample.rngValid = state.afterIdle.rngValid != 0;
        sample.retailTimer = report.playbackTimers[i];
        sample.retailTimerMatched = true;
        sample.missionAudio = report.playbackMissionAudio[i];
        sample.engineAudio = report.playbackEngineAudio[i];
        sample.gameplayTrace = report.playbackGameplay[i];
        sample.sampled = sample.verified = true;
        if (!sample.rngValid || !jp::CapturedClock(sample.retailTimer).count || !sample.missionAudio.Complete())
            return false;
        timeline.original.push_back(timeline.Capture(timeline.original.size(), sample));
    }
    return true;
}

bool AppendControlTraceBatch(Timeline& timeline, const jp::Report& report, LONG frames,
                             LONG start, std::size_t offset) {
    if (timeline.branch.empty()) {
        timeline.branchStart = static_cast<std::size_t>(start);
        timeline.branching = true;
    }
    for (LONG i = 0; i < frames; ++i) {
        const auto& state = report.playerAfter[i];
        jp::ControlFrame sample{};
        sample.input = report.inputs[i].input;
        sample.keyboardEvents = report.inputs[i].keyboardEvents;
        sample.worldInput = report.inputs[i].worldInput;
        sample.retail = report.playbackRetail[i];
        sample.budget = report.inputs[i].budget;
        sample.gameplay = jp::GameplayDigest(state);
        sample.rngSeed = state.afterIdle.rngSeed;
        sample.rngValid = state.afterIdle.rngValid != 0;
        sample.retailTimer = report.playbackTimers[i];
        sample.retailTimerMatched = true;
        sample.missionAudio = report.playbackMissionAudio[i];
        sample.engineAudio = report.playbackEngineAudio[i];
        sample.gameplayTrace = report.playbackGameplay[i];
        sample.sampled = sample.verified = true;
        const auto cursor = static_cast<std::size_t>(start) + offset + static_cast<std::size_t>(i);
        timeline.branch.push_back(timeline.Capture(cursor, sample));
    }
    return true;
}

void AppendRetakeRemainder(Timeline& timeline, const tas::Movie& movie, std::size_t end = SIZE_MAX) {
    const auto schema = movie.settings.adapterSchema;
    for (auto i = timeline.original.size(); i < (std::min)(end, movie.frames.size()); ++i) {
        const auto& frame = movie.frames[i];
        jp::InputSample input{};
        jp::RetailClockFrame clock{};
        jp::ControlFrame sample{};
        if (!jp::DecodeMovieInput(frame, input, schema, &clock, &sample.missionAudio, &sample.engineAudio) ||
            frame.gameplay[12] != 1)
            throw std::runtime_error("The remainder of the take is missing valid JP samples");
        sample.input = input.input;
        sample.keyboardEvents = input.keyboardEvents;
        sample.worldInput = input.worldInput;
        sample.retail = input.retail;
        sample.budget = input.budget;
        for (unsigned byte = 0; byte < 8; ++byte)
            sample.gameplay |= static_cast<std::uint64_t>(frame.gameplay[byte]) << (byte * 8);
        for (unsigned byte = 0; byte < 4; ++byte)
            sample.rngSeed |= static_cast<DWORD>(frame.gameplay[8 + byte]) << (byte * 8);
        sample.rngValid = true;
        jp::RecordedFrame recorded(sample);
        recorded.clock = clock;
        timeline.original.push_back({std::move(recorded), {}, {}, 0, SIZE_MAX,
            input.retail.savedClip ? input.retail.savedClip : timeline.RetailClipAt(i)});
    }
}

bool CaptureOrVerifyDraft(const jp::Report& report, const tas::Movie& draft, tas::Settings settings,
                          std::optional<tas::Movie>& candidate) {
    if (candidate)
        return VerifyMovie(report, *candidate);
    const auto frames = draft.frames.size();
    if (!std::all_of(report.playerAfter, report.playerAfter + frames,
                     [](const auto& state) { return state.afterIdle.rngValid != 0; })) {
        Note("The draft pass has a missing RNG sample.");
        return false;
    }
    settings.adapterSchema = jp::keyboardMovieSchema;
    candidate = CaptureDriveMovie(report, settings, frames);
    candidate->rerecords = draft.rerecords;
    std::printf("draft captured frames=%zu. Load the checkpoint again with F8 and F9 to verify.\n", frames);
    return true;
}

void PrintCheckpointRng(const Checkpoint& checkpoint) {
    std::printf("rng checkpoint slotSha256=");
    WriteFingerprint(stdout, checkpoint.slot);
    if (checkpoint.rngSeed)
        std::printf(" seed=%08lx\n", *checkpoint.rngSeed);
    else
        std::puts(" seed=unavailable");
    std::fflush(stdout);
}

void PrintStepRng(const jp::ControlBoundary& boundary, bool replaying) {
    const auto& frame = boundary.lastStep;
    std::printf("rng step cursor=%ld mode=%s", boundary.cursor - 1, replaying ? "replay" : "live");
    if (frame.rngStepValid) {
        std::printf(" before=%08lx after=%08lx draws=%lu reseeds=%lu chain=%s",
                    frame.rngStepBefore, frame.rngStepAfter, frame.rngDraws, frame.rngSeedCalls,
                    frame.rngChainMatched ? "matched" : "differed");
        if (frame.rngWorldValid)
            std::printf(" beforeWorld=%08lx drawsBeforeWorld=%lu reseedsBeforeWorld=%lu",
                        frame.rngWorldSeed, frame.rngDrawsBeforeWorld, frame.rngSeedCallsBeforeWorld);
        std::putchar('\n');
    } else {
        std::puts(" chain=unavailable");
    }
    std::fflush(stdout);
}

void PrintSeed(const char* field, const jp::ControlBoundary* boundary) {
    if (boundary && boundary->rngValid)
        std::printf(" %s=%08lx", field, boundary->rngSeed);
    else
        std::printf(" %s=unavailable", field);
}

void PrintStreamCursorInterval(const char* operation, const jp::ControlBoundary& before,
                               const jp::ControlBoundary& after, const jp::ControlBoundary* saved = nullptr) {
    const auto printSector = [](const char* field, const jp::ControlBoundary& sample) {
        if (sample.cdLastSectorValid)
            std::printf(" %s=%08lx", field, sample.cdLastSector);
        else
            std::printf(" %s=unavailable", field);
    };
    std::printf("streaming cursor %s", operation);
    printSector("before", before);
    printSector("after", after);
    if (saved)
        printSector("beforeSave", *saved);
    std::putchar('\n');
    std::fflush(stdout);
}

void PrintRetailReplayEvents(jp::Report& report, LONG& logged) {
    const auto count = jp::Read(report.retailReplayCount);
    while (logged < count) {
        const auto& event = report.retailReplayEvents[logged++];
        std::printf("retail replay source=%s mode=%u->%u F1=%u F2=%u F3=%u timer=%lu->%lu gameMs=%lu->%lu\n",
                    event.stepped ? "step" : "idle", static_cast<unsigned>(event.modeBefore),
                    static_cast<unsigned>(event.modeAfter), static_cast<unsigned>((event.keys & 1) != 0),
                    static_cast<unsigned>((event.keys & 2) != 0), static_cast<unsigned>((event.keys & 4) != 0),
                    event.timerBefore, event.timerAfter, event.msBefore, event.msAfter);
        std::fflush(stdout);
    }
}

const char* CutsceneStateName(jp::CutsceneSkip state) {
    switch (state) {
    case jp::CutsceneSkip::Loading: return "loading";
    case jp::CutsceneSkip::Waiting: return "waiting";
    case jp::CutsceneSkip::Ready: return "ready";
    case jp::CutsceneSkip::Accepted: return "accepted";
    default: return "inactive";
    }
}

bool FinishRngInterval(jp::Report& report, const char* label, LONG begin,
                       const jp::ControlBoundary& before, const jp::ControlBoundary* after,
                       const jp::ControlBoundary* checkpoint) {
    InterlockedExchange(&report.rngTraceActive, 0);
    const auto deadline = GetTickCount64() + 100;
    while (jp::Read(report.rngTraceWriters) && GetTickCount64() < deadline)
        Sleep(1);
    const bool drained = !jp::Read(report.rngTraceWriters);
    const auto end = jp::Read(report.rngTraceWriteCount);
    const auto count = end - begin;
    const auto skipped = count > jp::rngTraceLimit ? count - jp::rngTraceLimit : 0;
    std::printf("rng interval %s", label);
    PrintSeed("before", &before);
    PrintSeed("after", after);
    if (checkpoint)
        PrintSeed("beforeSave", checkpoint);
    const bool installed = jp::Read(report.rngTraceInstalled) != 0;
    std::printf(" hook=%s calls=%ld truncated=%ld writersDrained=%s\n",
                installed ? "ready" : "unavailable",
                count, skipped, drained ? "yes" : "no");
    if (drained) {
        for (auto ticket = begin + skipped + 1; ticket <= end; ++ticket) {
            auto& event = report.rngEvents[(ticket - 1) % jp::rngTraceLimit];
            if (jp::Read(event.stamp) != ticket) {
                std::printf("rng call unavailable seq=%ld\n", ticket);
                continue;
            }
            std::printf("rng call seq=%ld type=%s thread=%lu main=%s return=%08lx seedBefore=%08lx",
                        ticket, event.seedCall ? "seed" : "draw", event.thread,
                        event.thread == report.gameThread ? "yes" : "no", event.caller, event.seed);
            if (event.seedCall)
                std::printf(" argument=%08lx", event.argument);
            std::putchar('\n');
        }
    }
    std::fflush(stdout);
    return installed && drained && count == 0;
}

void PrintFrameRng(const jp::PlaybackRngTrace& trace, unsigned pass, const char* mode, bool compact = false,
                   unsigned firstFrame = 0) {
    const auto movieFrame = firstFrame + trace.frame;
    const auto count = (std::min)(trace.count, static_cast<unsigned>(std::size(trace.events)));
    const auto beforeCount = (std::min)(trace.beforeWorldCount, count);
    const bool boundary = trace.reachedWorld && trace.worldSeedValid && trace.beforeWorldCount <= count;
    const auto chain = [&](DWORD seed, DWORD end, unsigned begin, unsigned finish, bool complete) {
        if (!complete)
            return "incomplete";
        for (unsigned i = begin; i < finish; ++i) {
            const auto& event = trace.events[i];
            if (event.seed != seed)
                return "differed";
            seed = event.seedCall ? event.argument : event.seed * jp::rngMultiplier + jp::rngIncrement;
        }
        return seed == end ? "matched" : "differed";
    };
    const auto before = chain(trace.startSeed, trace.worldSeed, 0, beforeCount,
                              trace.started && boundary && !trace.beforeWorldDropped);
    const auto after = chain(trace.worldSeed, trace.endSeed, beforeCount, count,
                             boundary && trace.ended && trace.endSeedValid && !trace.dropped && count == trace.count);
    std::printf("rng %s trace pass=%u frame=%u start=%08lx beforeWorld=%08lx calls=%u dropped=%u chain=%s\n",
                mode, pass, movieFrame, trace.startSeed, trace.worldSeed, beforeCount, trace.beforeWorldDropped, before);
    std::printf("rng %s after world pass=%u frame=%u afterIdle=%08lx calls=%u dropped=%u chain=%s\n",
                mode, pass, movieFrame, trace.endSeed, trace.reachedWorld ? count - beforeCount : 0,
                trace.dropped - trace.beforeWorldDropped, after);
    const auto dustCount = (std::min)(trace.dustCount, static_cast<unsigned>(std::size(trace.dust)));
    if (trace.dustHook) {
        for (unsigned i = 0; i < dustCount; ++i) {
            const auto& sample = trace.dust[i];
            std::printf("foot dust %s pass=%u frame=%u sample=%u position=(%.6f,%.6f,%.6f) "
                        "camera=(%.6f,%.6f,%.6f) rangeSquared=%.6f poolAvailable=%u spawned=%u\n",
                        mode, pass, movieFrame, i + 1, sample.position[0], sample.position[1], sample.position[2],
                        sample.camera[0], sample.camera[1], sample.camera[2], sample.rangeSquared,
                        sample.poolAvailable, sample.spawned);
        }
        if (trace.dustCount > dustCount)
            std::printf("foot dust %s pass=%u frame=%u dropped=%u\n",
                        mode, pass, movieFrame, trace.dustCount - dustCount);
    }
    const auto& population = trace.population;
    if (population.observed) {
        std::printf("population %s pass=%u frame=%u allowGenerate=%d hookMask=%x addCalls=%u firstAddSite=%08lx",
                    mode, pass, movieFrame, population.allowGenerate, population.hookMask,
                    population.addCalls, population.firstAddSite);
        const auto print = [](const char* phase, const jp::PopulationSample& sample) {
            std::printf(" %s(wanted=%ld chaos=%ld area=%ld peds=%ld initial=%u blocked=%u)", phase,
                        sample.wanted, sample.chaos, sample.area, sample.pedCount,
                        static_cast<unsigned>(sample.startupCountdown), static_cast<unsigned>(sample.spawnBlocked));
        };
        print("entry", population.entry);
        if (population.addCalls)
            print("firstAdd", population.firstAdd);
        print("exit", population.exit);
        std::putchar('\n');
    }
    for (unsigned i = 0; i < trace.pathSearchCount; ++i) {
        const auto& path = trace.pathSearches[i];
        std::printf("pedestrian path %s pass=%u frame=%u search=%u cursor=%lu->%lu nodes=%lu+%lu "
                    "center=(%.6f,%.6f) limits=(%.6f,%.6f,%.6f,%.6f) draws=%u firstDraw=%u "
                    "ground=%u/%u lastGround=(%.6f,%.6f,%.6f)->%.6f found=%d",
                    mode, pass, movieFrame, i + 1, path.entryNode, path.exitNode, path.firstNode, path.nodeCount,
                    path.center[0], path.center[1], path.limits[0], path.limits[1], path.limits[2], path.limits[3],
                    path.rngCalls, path.rngIndex + 1, path.groundHits, path.groundChecks,
                    path.lastGroundPoint[0], path.lastGroundPoint[1], path.lastGroundPoint[2], path.lastGroundHeight,
                    path.found);
        if (path.found)
            std::printf(" link=%d->%d position=(%.6f,%.6f,%.6f)", path.nodeA, path.nodeB,
                        path.position[0], path.position[1], path.position[2]);
        std::putchar('\n');
        std::printf("pedestrian path candidates %s pass=%u frame=%u search=%u links=%u",
                    mode, pass, movieFrame, i + 1, path.candidateCount);
        const auto candidates = (std::min)(path.candidateCount, static_cast<unsigned>(std::size(path.candidates)));
        for (unsigned j = 0; j < candidates; ++j) {
            const auto& candidate = path.candidates[j];
            std::printf(" %d->%d:%u", candidate.nodeA, candidate.nodeB, candidate.draws);
        }
        std::putchar('\n');
        std::printf("pedestrian path camera %s pass=%u frame=%u search=%u matrix=", mode, pass, movieFrame, i + 1);
        for (const auto word : path.cameraMatrix)
            std::printf(" %08lx", word);
        std::printf(" planes=");
        for (const auto word : path.frustum)
            std::printf(" %08lx", word);
        std::putchar('\n');
    }
    if (compact) {
        std::printf("rng %s callers pass=%u frame=%u", mode, pass, movieFrame);
        for (unsigned i = 0; i < count; ++i) {
            const auto& event = trace.events[i];
            if (event.seedCall)
                std::printf(" %08lx=%08lx", event.caller, event.argument);
            else if (event.audioServiceCaller)
                std::printf(" %08lx@%08lx", event.caller, event.audioServiceCaller);
            else
                std::printf(" %08lx", event.caller);
        }
        std::putchar('\n');
        return;
    }
    for (unsigned i = 0; i < count; ++i) {
        const auto& event = trace.events[i];
        const auto phase = !trace.reachedWorld ? "unknown" : i < beforeCount ? "before" : "after";
        std::printf("rng %s call pass=%u frame=%u index=%u type=%s return=%08lx seedBefore=%08lx phase=%s",
                    mode, pass, movieFrame, i + 1, event.seedCall ? "seed" : "draw", event.caller, event.seed, phase);
        if (event.seedCall)
            std::printf(" argument=%08lx", event.argument);
        if (event.audioServiceCaller)
            std::printf(" audioServiceReturn=%08lx", event.audioServiceCaller);
        std::putchar('\n');
    }
}

enum class ProviderResult { Waiting, Complete, GraphicsFailed };

// A disk load can acknowledge completion even when recreating a resource failed.
ProviderResult CheckProviderResult(const std::filesystem::path& path, std::streamoff& offset, Pending pending,
                                   unsigned slot) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.seekg(offset))
        return ProviderResult::Waiting;
    const auto marker = "Savestate " + std::to_string(slot) + (pending == Save ? " saved" : " loaded");
    const auto loadPrefix = "load slot " + std::to_string(slot) + ": ";
    std::string line;
    bool acknowledged = false;
    while (std::getline(stream, line)) {
        if (stream.eof())
            break;
        offset = stream.tellg();
        if (pending == Load && line.find(loadPrefix) != std::string::npos &&
            line.find("graphics objects could not be re-created") != std::string::npos)
            return ProviderResult::GraphicsFailed;
        acknowledged = acknowledged || line.find(marker) != std::string::npos;
    }
    return acknowledged ? ProviderResult::Complete : ProviderResult::Waiting;
}

void ReadProviderSlot(const std::filesystem::path& path, std::streamoff& offset, unsigned& selected) {
    std::ifstream stream(path, std::ios::binary);
    if (!stream.seekg(offset))
        return;
    std::string line;
    while (std::getline(stream, line)) {
        if (stream.eof())
            break;
        offset = stream.tellg();
        const auto position = line.find(" Slot ");
        if (position == std::string::npos)
            continue;
        const auto end = line.data() + line.size();
        unsigned slot;
        const auto parsed = std::from_chars(line.data() + position + 6, end, slot);
        if (parsed.ec == std::errc{} && parsed.ptr != end && *parsed.ptr == ':' &&
            slot >= 1 && slot <= checkpointSlotCount)
            selected = slot;
    }
}

void UnregisterMouseKeys() {
    for (int i = 0; i < static_cast<int>(std::size(mouseKeys)); ++i) {
        UnregisterHotKey(nullptr, mouseKeyBase + i);
        if (i)
            UnregisterHotKey(nullptr, coarseMouseKeyBase + i);
    }
}

bool RegisterMouseKeys() {
    for (int i = 0; i < static_cast<int>(std::size(mouseKeys)); ++i) {
        if (!RegisterHotKey(nullptr, mouseKeyBase + i, MOD_NOREPEAT, mouseKeys[i].key)) {
            std::fprintf(stderr, "Could not register Numpad %u (Windows error %lu).\n",
                         mouseKeys[i].key - VK_NUMPAD0, GetLastError());
            UnregisterMouseKeys();
            return false;
        }
        if (i && !RegisterHotKey(nullptr, coarseMouseKeyBase + i, MOD_CONTROL | MOD_NOREPEAT, mouseKeys[i].key))
            std::fprintf(stderr, "Could not register Ctrl+Numpad %u (Windows error %lu).\n",
                         mouseKeys[i].key - VK_NUMPAD0, GetLastError());
    }
    return true;
}

void UnregisterFrameKeys() {
    for (const auto& hotkey : frameKeys)
        UnregisterHotKey(nullptr, hotkey.id);
    UnregisterHotKey(nullptr, mouseModeKey);
    UnregisterHotKey(nullptr, continuousKey);
    UnregisterHotKey(nullptr, continuousShiftKey);
    for (const auto modifiers : stepModifiers)
        UnregisterHotKey(nullptr, modifiedStepBase + static_cast<int>(modifiers));
}

void RegisterFrameKeys(bool recordManual, bool repeatStep, bool& canToggleMouse, bool& canRecordContinuously) {
    canToggleMouse = false;
    canRecordContinuously = false;
    for (const auto& hotkey : frameKeys) {
        const auto modifiers = repeatStep && hotkey.key == stepVk ? 0U : MOD_NOREPEAT;
        if (!RegisterHotKey(nullptr, hotkey.id, modifiers, hotkey.key)) {
            const auto error = GetLastError();
            UnregisterFrameKeys();
            std::fprintf(stderr, "Could not register Insert, Page Down and Page Up (Windows error %lu). "
                         "Release the conflicting shortcut and refocus Vice City.\n", error);
            return;
        }
    }
    for (const auto modifiers : stepModifiers) {
        if (!RegisterHotKey(nullptr, modifiedStepBase + static_cast<int>(modifiers), modifiers | MOD_NOREPEAT, stepVk))
            std::fprintf(stderr, "Could not register %s%s%sPage Down (Windows error %lu).\n",
                         modifiers & MOD_CONTROL ? "Ctrl+" : "", modifiers & MOD_ALT ? "Alt+" : "",
                         modifiers & MOD_SHIFT ? "Shift+" : "", GetLastError());
    }
    if (recordManual) {
        canToggleMouse = RegisterHotKey(nullptr, mouseModeKey, MOD_CONTROL | MOD_NOREPEAT, freezeVk) != FALSE;
        if (!canToggleMouse)
            std::fprintf(stderr, "Could not register Ctrl+Insert for mouse mode (Windows error %lu).\n", GetLastError());
        canRecordContinuously = RegisterHotKey(nullptr, continuousKey, MOD_NOREPEAT, VK_HOME) != FALSE;
        if (!canRecordContinuously)
            std::fprintf(stderr, "Could not register Home for 30 FPS recording (Windows error %lu).\n", GetLastError());
        // Shift is usually held while resuming play, so accept Shift+Home too.
        RegisterHotKey(nullptr, continuousShiftKey, MOD_SHIFT | MOD_NOREPEAT, VK_HOME);
    }
}

void UnregisterKeys() {
    for (const auto& hotkey : sessionKeys)
        UnregisterHotKey(nullptr, hotkey.id);
    UnregisterHotKey(nullptr, rewindKey);
    UnregisterHotKey(nullptr, saveDriveCheckpointKey);
    UnregisterHotKey(nullptr, rewindDriveCheckpointKey);
    UnregisterHotKey(nullptr, seekKey);
    UnregisterHotKey(nullptr, timelineKey);
    UnregisterHotKey(nullptr, cursorLockKey);
    UnregisterFrameKeys();
    UnregisterMouseKeys();
}

std::vector<jp::InputSample> RetailTestInputs() {
    std::vector<jp::InputSample> trace(jp::retailTestFrames);
    for (unsigned i = 0; i < trace.size(); ++i) {
        auto& frame = trace[i];
        frame.timerFrame = i;
        auto& input = frame.input;
        if (i) {
            input.keyboardOld = trace[i - 1].input.keyboardNew;
            input.controllerOld = trace[i - 1].input.controllerNew;
        }
        if (i == 0)
            input.keyboardNew[2] = 0xFF; // F2
        else if (i == jp::retailTestOpen)
            input.keyboardNew[4] = 0xFF; // F3
        else if (i == jp::retailTestExit)
            input.keyboardNew[0] = 0xFF; // F1
        else if (i > jp::retailTestExit)
            input.controllerNew[0x20] = 0xFF; // Accelerate
    }
    return trace;
}

std::filesystem::path RetailTestClip(const std::filesystem::path& directory, unsigned pass) {
    return directory / (L"retail-test-" + std::to_wstring(pass) + L".rep");
}

bool SetRetailPath(char (&clipPath)[MAX_PATH], const std::filesystem::path& path) {
    const bool utf8 = GetACP() == CP_UTF8;
    BOOL substituted = FALSE;
    return path.is_absolute() &&
        WideCharToMultiByte(CP_ACP, utf8 ? WC_ERR_INVALID_CHARS : WC_NO_BEST_FIT_CHARS, path.c_str(), -1,
                            clipPath, static_cast<int>(std::size(clipPath)), nullptr,
                            utf8 ? nullptr : &substituted) > 0 && !substituted;
}

bool SetRetailTestClip(jp::Report& report, const std::filesystem::path& path) {
    return SetRetailPath(report.retailTest.clipPath, path);
}

bool SaveRetailTestLog(const std::filesystem::path& directory, jp::Report& report, unsigned pass) {
    const auto clip = RetailTestClip(directory, pass);
    const auto fingerprint = FingerprintSlot(clip);
    const auto filename = L"retail-test-" + std::to_wstring(pass) + L".log";
    std::FILE* output;
    if (_wfopen_s(&output, (directory / filename).c_str(), L"wb"))
        return false;
    const auto& test = report.retailTest;
    std::fprintf(output, "retail test pass=%u fileHooks=%ld writeOpened=%u readOpened=%u clipSha256=",
                 pass, jp::Read(report.retailReplayFileHooks), static_cast<unsigned>(test.writeOpened),
                 static_cast<unsigned>(test.readOpened));
    if (fingerprint)
        WriteFingerprint(output, *fingerprint);
    else
        std::fputs("unavailable", output);
    std::fputc('\n', output);

    unsigned firstDifference = 0;
    const auto played = static_cast<unsigned>(jp::Read(report.played));
    for (unsigned i = 0; i < jp::retailTestFrames; ++i) {
        const auto& sample = test.frames[i];
        const auto& event = sample.update;
        const auto before = i > jp::retailTestOpen && i <= jp::retailTestExit ? jp::retailPlaybackMode : 0;
        const auto after = i >= jp::retailTestOpen && i < jp::retailTestExit ? jp::retailPlaybackMode : 0;
        const unsigned keys = i == 0 ? 2 : i == jp::retailTestOpen ? 4 : i == jp::retailTestExit ? 1 : 0;
        if (!firstDifference && (!sample.observed || i >= played || event.modeBefore != before ||
                                 event.modeAfter != after || event.keys != keys || !report.playerAfter[i].afterIdle.rngValid))
            firstDifference = i + 1;
        if (sample.observed)
            std::fprintf(output, "frame %u keys=%u mode=%u->%u timer=%lu->%lu gameMs=%lu->%lu\n",
                         i + 1, static_cast<unsigned>(event.keys), static_cast<unsigned>(event.modeBefore),
                         static_cast<unsigned>(event.modeAfter), event.timerBefore, event.timerAfter,
                         event.msBefore, event.msAfter);
    }
    const bool written = !std::ferror(output);
    const bool closed = std::fclose(output) == 0;
    std::printf("retail test log pass=%u file=%ls firstUnexpectedFrame=%u\n",
                pass, filename.c_str(), firstDifference);
    return written && closed && !firstDifference && test.writeOpened && test.readOpened && fingerprint.has_value();
}

bool SaveDriveLog(const std::filesystem::path& directory, jp::Report& report,
                  const Checkpoint& checkpoint, unsigned pass, bool restoredRng, bool rewind = false,
                  LONG firstFrame = 0, LONG totalFrames = 0, LONG startFrame = 0) {
    const auto filename = (rewind ? L"rewind-" : L"drive-") + std::to_wstring(GetCurrentProcessId()) + L"-" +
                          std::to_wstring(pass) + L".log";
    std::FILE* output;
    const auto mode = firstFrame == startFrame ? L"wb" : L"ab";
    if (_wfopen_s(&output, (directory / filename).c_str(), mode))
        return false;
    if (firstFrame == startFrame) {
        std::fprintf(output, "drive pass=%u mode=%s slotSha256=", pass, restoredRng ? "restore" : "observe");
        WriteFingerprint(output, checkpoint.slot);
        std::fputc('\n', output);
    }
    const bool written = WritePlayback(output, report, false, false, firstFrame, totalFrames);
    const bool closed = std::fclose(output) == 0;
    std::printf("%s log pass=%u file=%ls\n", rewind ? "rewind" : "drive", pass, filename.c_str());
    const auto frames = jp::Read(report.played);
    const bool attemptedExtra = jp::Read(report.playbackError) == jp::missionAudioTraceError &&
        frames >= 0 && frames < jp::Read(report.playbackCount) && frames < static_cast<LONG>(jp::captureLimit);
    const auto traceFrames = frames + attemptedExtra;
    bool traceSaved = true;
    if (std::ranges::any_of(std::span(report.playbackGameplay).first(traceFrames), &jp::GameplayTrace::captured)) {
        const auto tracePath = directory / (L"gameplay-" + filename);
        if (!_wfopen_s(&output, tracePath.c_str(), mode)) {
            if (firstFrame == startFrame) {
                if (report.traceMissionScripts)
                    std::fprintf(output, "mission script hooks=%x\n", report.missionScriptHooks);
                std::fputs("gameplay lighting at replay start", output);
                WriteSceneLighting(output, report.playerBefore.lighting);
                std::fputc('\n', output);
            }
            for (LONG i = 0; i < traceFrames; ++i) {
                if (i == frames)
                    std::fprintf(output, "failed gameplay update movieFrame=%ld\n", firstFrame + i + 1);
                WriteGameplayTrace(output, firstFrame + i + 1, report.playbackGameplay[i]);
                WriteEngineAudioStep(output, firstFrame + i + 1, report.playbackEngineAudio[i]);
            }
            const bool traceWritten = !std::ferror(output);
            const bool traceClosed = std::fclose(output) == 0;
            traceSaved = traceWritten && traceClosed;
            if (traceSaved)
                std::printf("gameplay trace pass=%u file=%ls\n", pass, tracePath.filename().c_str());
            else
                std::printf("gameplay trace write failed for pass %u\n", pass);
        } else {
            traceSaved = false;
            std::printf("gameplay trace could not be opened for pass %u\n", pass);
        }
    }
    return written && closed && (!totalFrames || traceSaved);
}

void WritePedStreamState(std::FILE* output, const jp::PedStreamState& state) {
    std::fprintf(output, "initialized=%u countdown=%ld group=%ld groupValid=%u selected=%ld requests=%ld "
                 "channelError=%ld channels=%ld/%ld",
                 static_cast<unsigned>(state.initialized), state.countdown, state.group,
                 static_cast<unsigned>(state.groupValid), state.selectedCount, state.requests,
                 state.channelError, state.channelState[0], state.channelState[1]);
    if (!state.sampledModels) {
        std::fputc('\n', output);
        return;
    }
    std::fputs(" slots=", output);
    bool wroteSlot = false;
    for (unsigned i = 0; i < jp::pedStreamSlots; ++i) {
        const auto& slot = state.slots[i];
        if (slot.selected) {
            std::fprintf(output, "%s%u:%ld/%ld/%ld", wroteSlot ? "," : "", i, slot.model, slot.references, slot.loadState);
            wroteSlot = true;
        }
    }
    std::fputc('\n', output);
}

void WritePedGateFields(std::FILE* output, const jp::PedStreamFrame& frame) {
    if (frame.gateCalls)
        std::fprintf(output, " gateRequests=%ld area=%ld disabled=%u cutscene=%u priority=%u replay=%u",
                     frame.gateRequests, frame.gateArea, static_cast<unsigned>(frame.gateDisabled),
                     static_cast<unsigned>(frame.gateCutscene), static_cast<unsigned>(frame.gatePriority),
                     static_cast<unsigned>(frame.gateReplay));
}

void SavePedStreamLog(const std::filesystem::path& directory, jp::Report& report, unsigned pass) {
    const auto& trace = report.pedStream;
    const auto frames = (std::min)(trace.limit, static_cast<unsigned>(jp::Read(report.played)));
    const bool boundaries = trace.mode == jp::PedStreamMode::Boundaries;
    const bool single = trace.mode == jp::PedStreamMode::Once;
    const bool countdown = trace.mode == jp::PedStreamMode::Countdown;
    const bool gate = trace.mode == jp::PedStreamMode::Gate;
    const unsigned targets[]{trace.target, trace.secondTarget};
    const auto gateSampled = [&](unsigned target) {
        return trace.hookMask && target && target <= frames && trace.frames[target - 1].sampledBeforeWorld;
    };
    unsigned captured = trace.sampledInitial ? frames : 0;
    unsigned expected = trace.limit;
    const char* mode = "calls";
    if (boundaries) mode = "boundary";
    if (single) {
        mode = "single";
        captured = trace.sampledTarget ? 1 : 0;
        expected = 1;
    }
    if (countdown) mode = "countdown";
    if (gate) {
        mode = "gate";
        captured = static_cast<unsigned>(gateSampled(trace.target)) +
                   static_cast<unsigned>(gateSampled(trace.secondTarget));
        expected = trace.secondTarget ? 2 : 1;
    }
    const auto filename = L"streaming-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                          std::to_wstring(pass) + L".log";
    std::FILE* output;
    if (_wfopen_s(&output, (directory / filename).c_str(), L"wb")) {
        std::printf("ped streaming log unavailable pass=%u\n", pass);
        return;
    }
    std::fprintf(output, "ped streaming pass=%u hookMask=%x frames=%u expected=%u mode=%s\n",
                 pass, trace.hookMask, captured, expected, mode);
    if (gate) {
        for (const auto target : targets) {
            if (!gateSampled(target))
                continue;
            const auto& frame = trace.frames[target - 1];
            std::fprintf(output, "frame %u gateCalls=%u countdownEntry=%ld channelErrorEntry=%ld countdownWorld=%ld",
                         target, frame.gateCalls, frame.before.countdown, frame.before.channelError, frame.after.countdown);
            WritePedGateFields(output, frame);
            if (frame.gateCalls)
                std::fprintf(output, " countdownGate=%ld channelsGate=%ld/%ld", frame.gateCountdown,
                             frame.before.channelState[0], frame.before.channelState[1]);
            std::fputc('\n', output);
        }
    } else if (single && trace.sampledTarget) {
        std::fprintf(output, "frame %u beforeWorld ", trace.target);
        WritePedStreamState(output, trace.targetState);
    } else if (countdown && trace.sampledInitial) {
        std::fprintf(output, "initial countdown=%ld\n", trace.initial.countdown);
        for (unsigned i = 0; i < frames; ++i)
            std::fprintf(output, "frame %u beforeWorld countdown=%ld\n", i + 1, trace.countdowns[i]);
        if (trace.sampledTarget) {
            std::fprintf(output, "frame %u sampleBeforeWorld ", trace.target);
            WritePedStreamState(output, trace.targetState);
        }
    } else if (trace.sampledInitial) {
        std::fputs("initial ", output);
        WritePedStreamState(output, trace.initial);
        for (unsigned i = 0; i < frames; ++i) {
            const auto& frame = trace.frames[i];
            if (!boundaries) {
                std::fprintf(output, "frame %u gateCalls=%u zoneCalls=%u sceneCalls=%u",
                             i + 1, frame.gateCalls, frame.zoneCalls, frame.sceneCalls);
                WritePedGateFields(output, frame);
                std::fputc('\n', output);
            }
            if (boundaries ? frame.sampledAfterPads : frame.zoneCalls != 0) {
                std::fprintf(output, "frame %u %s ", i + 1, boundaries ? "afterPads" : "before");
                WritePedStreamState(output, frame.before);
            }
            if (boundaries ? frame.sampledBeforeWorld : frame.zoneCalls != 0) {
                std::fprintf(output, "frame %u %s ", i + 1, boundaries ? "beforeWorld" : "after");
                WritePedStreamState(output, frame.after);
            }
        }
    }
    const bool written = std::ferror(output) == 0;
    const bool closed = std::fclose(output) == 0;
    if (written && closed)
        std::printf("ped streaming log pass=%u file=%ls hookMask=%x\n", pass, filename.c_str(), trace.hookMask);
    else
        std::printf("ped streaming log write failed pass=%u\n", pass);
}

void SaveStreamIoLog(const std::filesystem::path& directory, jp::Report& report, unsigned pass) {
    const auto& trace = report.streamIo;
    const auto frames = (std::min)(trace.limit, static_cast<unsigned>(jp::Read(report.played)));
    const auto events = (std::min)(trace.count, static_cast<unsigned>(std::size(trace.events)));
    const auto selections = (std::min)(trace.selectionCount, static_cast<unsigned>(std::size(trace.selections)));
    const auto filename = L"streaming-io-" + std::to_wstring(GetCurrentProcessId()) + L"-" +
                          std::to_wstring(pass) + L".log";
    std::FILE* output;
    if (_wfopen_s(&output, (directory / filename).c_str(), L"wb")) {
        std::printf("streaming I/O log unavailable pass=%u\n", pass);
        return;
    }
    std::fprintf(output, "streaming I/O pass=%u hookMask=%02x frames=%u expected=%u events=%u dropped=%u "
                 "selections=%u selectionsDropped=%u emptySelections=%u firstNormalReadFrame=%u\n",
                 pass, trace.hookMask, frames, trace.limit, events, trace.dropped, selections, trace.selectionsDropped,
                 trace.emptySelections, trace.firstNormalReadFrame);
    if (trace.hookMask & jp::streamingSelectMask)
        std::fprintf(output, "initial lastSector=%08lx\n", trace.initialLastSector);
    for (unsigned i = 0; i < frames; ++i) {
        const auto& priority = trace.priority[i];
        std::fprintf(output, "frame %u priority entry=%u beforeWorld=%u afterIdle=%u\n", i + 1,
                     static_cast<unsigned>(priority.entry), static_cast<unsigned>(priority.beforeWorld),
                     static_cast<unsigned>(priority.afterIdle));
    }
    for (unsigned i = 0; i < selections; ++i) {
        const auto& selection = trace.selections[i];
        const auto candidates = (std::min)(selection.candidateCount,
                                           static_cast<unsigned>(std::size(selection.candidates)));
        std::fprintf(output, "frame %u selection=%u lastSector=%08lx seekSector=%08lx priorityOnly=%ld "
                     "requests=%ld priorityRequests=%ld loadingPriority=%u selected=%ld candidates=%u "
                     "queueTruncated=%u invalidQueue=%u\n",
                     selection.frame, i + 1, selection.lastSector, selection.seekSector, selection.priorityOnly,
                     selection.requests, selection.priorityRequests, static_cast<unsigned>(selection.loadingPriority),
                     selection.selected, candidates, static_cast<unsigned>(selection.queueTruncated),
                     static_cast<unsigned>(selection.invalidQueue));
        for (unsigned j = 0; j < candidates; ++j) {
            const auto& candidate = selection.candidates[j];
            std::fprintf(output, "frame %u candidate selection=%u order=%u model=%lu sector=%08lx sectors=%lu "
                         "loadState=%u flags=%02x\n",
                         selection.frame, i + 1, j + 1, candidate.model, candidate.sector, candidate.sectors,
                         static_cast<unsigned>(candidate.state), static_cast<unsigned>(candidate.flags));
        }
    }
    for (unsigned i = 0; i < events; ++i) {
        const auto& event = trace.events[i];
        std::fprintf(output, "frame %u %s site=%08lx channel=%ld result=%ld requests=%ld priority=%u "
                     "channelState=%ld models=%ld/%ld/%ld/%ld",
                     event.frame, event.read ? "read" : "status", event.site, event.channel, event.result,
                     event.requests, static_cast<unsigned>(event.priority), event.channelState,
                     event.models[0], event.models[1], event.models[2], event.models[3]);
        if (event.read)
            std::fprintf(output, " sector=%08lx sectors=%lu", event.sector, event.sectors);
        std::fputc('\n', output);
    }
    const bool written = std::ferror(output) == 0;
    const bool closed = std::fclose(output) == 0;
    if (written && closed)
        std::printf("streaming I/O log pass=%u file=%ls hookMask=%02x\n", pass, filename.c_str(), trace.hookMask);
    else
        std::printf("streaming I/O log write failed pass=%u\n", pass);
}

unsigned ReadDiagnosticFrame(const std::filesystem::path& path, std::size_t replayFrames) {
    if (!std::filesystem::exists(path))
        return 0;
    std::ifstream options(path);
    unsigned frame = 0;
    std::string extra;
    if (!(options >> frame) || !frame || frame > replayFrames || (options >> extra) || !options.eof() || options.bad())
        throw std::runtime_error("Choose a diagnostic frame within the staged replay.");
    return frame;
}

bool ReadMissionAudioClock(const std::filesystem::path& path, jp::MissionAudioClockCatalog& catalog) {
    std::ifstream options(path);
    std::string tag, clip;
    if (!(options >> tag))
        return false;
    catalog.pauseStreams = tag == "VCTASJP-MISSION-CLOCK4";
    if (catalog.pauseStreams || tag == "VCTASJP-MISSION-CLOCK3") {
        unsigned count = 0;
        if (!(options >> count) || !count || count > jp::MissionAudioClockCatalog::capacity)
            return false;
        for (unsigned i = 0; i < count; ++i) {
            DWORD frames = 0;
            if (!(options >> clip >> frames) || !catalog.Add(clip, frames))
                return false;
        }
    } else {
        const bool legacy = tag == "VCTASJP-MISSION-CLOCK1";
        DWORD first = 0, second = 0;
        if ((!legacy && tag != "VCTASJP-MISSION-CLOCK2") || !(options >> first >> second) ||
            !first || !second || first >= jp::captureLimit || second >= jp::captureLimit ||
            !catalog.Add("bud3_1a", first + legacy) || !catalog.Add("bud3_1b", second + legacy))
            return false;
    }
    return !(options >> clip) && options.eof() && !options.bad();
}

jp::PedStreamOptions ReadGateTargets(const std::filesystem::path& path, std::size_t replayFrames) {
    if (!std::filesystem::exists(path))
        return {};
    std::ifstream input(path);
    unsigned first = 0, second = 0;
    if (!(input >> first) || !first || first > replayFrames)
        throw std::runtime_error("Choose one or two gate trace frames within the staged replay.");
    input >> std::ws;
    if (!input.eof() && (!(input >> second) || !second || second > replayFrames))
        throw std::runtime_error("Choose one or two gate trace frames within the staged replay.");
    input >> std::ws;
    if (!input.eof() || input.bad())
        throw std::runtime_error("Invalid streaming gate trace targets.");
    if (second && second < first)
        std::swap(first, second);
    return {first, jp::PedStreamMode::Gate, first == second ? 0 : second};
}
}

bool ControlGame(jp::Report& report, HWND window, const wchar_t* providerLog, bool restoreCheckpointRng,
                 std::span<const jp::InputSample> driveTrace, bool preciseMouse, bool startFrozen) {
    DWORD gamePid = 0;
    GetWindowThreadProcessId(window, &gamePid);
    const std::unique_ptr<void, decltype(&CloseHandle)> gameProcess(
        gamePid ? OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION | SYNCHRONIZE, FALSE, gamePid) : nullptr,
        CloseHandle);
    const std::filesystem::path log(providerLog);
    const auto directory = log.parent_path();
    const auto slotPath = CheckpointPath(directory, 1);
    const auto seekPath = directory / L"seek-frame.txt";
    const auto importPath = directory / L"checkpoint-import.v1";
    const auto resumePath = directory / L"resume-checkpoint.v1";
    const auto exportPath = directory / L"checkpoint.v1";
    const auto moviePath = directory / L"movie-input.vctas";
    const auto settingsPath = directory / L"movie-settings.v1";
    const auto batchPath = directory / L"batch-frames.v1";
    const auto nativeDialoguePath = directory / L"native-dialogue-frame.v1";
    const auto draftPath = directory / L"draft-options.v1";
    const auto rngTracePath = directory / L"rng-trace-frame.v1";
    const auto rngMismatchPath = directory / L"rng-trace-mismatch.v1";
    const auto streamingTracePath = directory / L"streaming-trace-frame.v1";
    const auto streamingSamplePath = directory / L"streaming-sample-frame.v1";
    const auto streamingCountdownPath = directory / L"streaming-countdown-frame.v1";
    const auto streamingGatePath = directory / L"streaming-gate-frames.v1";
    const auto streamingIoPath = directory / L"streaming-io-frame.v1";
    const auto clockTracePath = directory / L"clock-trace.log";
    const auto clockPreviewPath = directory / L"clock-preview-frame.v1";
    const auto blurPreviewPath = directory / L"preview-without-blur.v1";
    const auto fadePreviewPath = directory / L"preview-without-fade.v1";
    const auto retakePath = directory / L"retake.v1";
    const auto missionTracePath = directory / L"trace-mission.v1";
    const auto missionAudioClockPath = directory / L"mission-audio-clock.v1";
    const auto retailTestPath = directory / L"retail-replay-test.v1";
    const auto controlTracePath = directory / L"control-trace.tsv";
    const auto constantRngPath = directory / L"constant-rng.v1";
    const auto floatRestorePath = directory / L"float-restore.v1";
    const auto noRestorePath = directory / L"no-restore.v1";
    const auto noDonorPath = directory / L"no-donor.v1";
    const auto traceScriptCommandsPath = directory / L"trace-script-commands.v1";
    std::error_code error;
    std::array<std::optional<Checkpoint>, checkpointSlotCount> checkpoints;
    auto& checkpoint = checkpoints.front();
    SavedTimelinePoints importedTimelineSnapshots;
    std::optional<tas::Settings> movieSettings;
    std::optional<tas::Movie> movie;
    std::optional<tas::Movie> clockReference;
    std::optional<tas::Movie> driveMovie;
    std::optional<DraftOptions> draft;
    std::optional<tas::Movie> draftCandidate;
    std::optional<GameWindowOptions> windowOptions;
    bool publishedDraft = false;
    bool retailTest = false;
    bool traceRngMismatch = false;
    bool retake = false;
    bool missionTrace = false;
    bool previewWithoutFade = false;
    unsigned rngTraceFrame = 0;
    unsigned streamingIoLimit = 0;
    unsigned clockPreviewFrame = 0;
    unsigned batchFrames = 0;
    unsigned nativeDialogueFrom = 0;
    jp::PedStreamOptions streaming;
    std::vector<jp::InputSample> movieTrace;
    std::vector<jp::InputSample> retailTrace;
    std::vector<jp::InputSample> controlTrace;
    std::size_t controlTraceOffset = 0;
    LONG controlTraceStart = 0;
    bool replayingControlTrace = false;
    if (!std::filesystem::is_regular_file(log, error)) {
        Note("Open the staged savestate game first. The provider log is missing.");
        return false;
    }
    if (jp::Read(report.command) != (startFrozen ? jp::Freeze : jp::Run) || jp::Read(report.captureState) != jp::CaptureIdle) {
        Note("The probe is busy. Wait for the other operation to finish.");
        return false;
    }
    const bool imported = std::filesystem::exists(importPath, error);
    if (error) {
        std::fputs("Could not check for imported checkpoint metadata.\n", stderr);
        return false;
    }
    try {
        windowOptions = ReadGameWindowOptions(directory / L"game-window.v1");
        batchFrames = ReadDiagnosticFrame(batchPath, jp::captureLimit);
        if (std::filesystem::is_regular_file(controlTracePath)) {
            if (!ReadTrace(controlTracePath.c_str(), controlTrace, jp::authoringFrameLimit))
                throw std::runtime_error("The control trace could not be read.");
            std::printf("control trace loaded frames=%zu\n", controlTrace.size());
            std::fflush(stdout);
        }
        report.missionAudioClock = {};
        report.clockTraceFrames = 0;
        report.missionAudioTraceFrames = 0;
        report.engineAudioTraceFrames = 0;
        const bool importMovie = std::filesystem::exists(moviePath);
        const bool resumeCheckpoint = std::filesystem::is_regular_file(resumePath);
        if (resumeCheckpoint) {
            std::ifstream resume(resumePath);
            std::string tag, extra;
            if (!imported || importMovie || !driveTrace.empty() || !std::filesystem::is_regular_file(settingsPath) ||
                !(resume >> tag) || tag != "VCTASJP-RESUME1" || resume >> extra || !resume.eof() || resume.bad())
                throw std::runtime_error("Checkpoint recovery needs its archived slot, metadata, and manual recording settings.");
        }
        retailTest = std::filesystem::exists(retailTestPath);
        {
            bool constantRng = false;
            if (std::filesystem::is_regular_file(constantRngPath)) {
                std::ifstream marker(constantRngPath);
                std::string tag, extra;
                constantRng = static_cast<bool>(marker >> tag) && tag == "VCTASJP-CONSTANT-RNG1" &&
                              !(marker >> extra);
            }
            InterlockedExchange(&report.constantRng, constantRng ? 1 : 0);
            InterlockedExchange(&report.rngReseeds, 0);
            if (constantRng) {
                std::printf("constant rng enabled seed=%lu (reseeds at pads, process and world entries)\n",
                            static_cast<unsigned long>(jp::constantRngSeed));
                std::fflush(stdout);
            }
            if (std::filesystem::is_regular_file(traceScriptCommandsPath)) {
                InterlockedExchange(&report.traceScriptCommands, 1);
                std::printf("script command log enabled (trace-script-commands.v1)\n");
                std::fflush(stdout);
            }
        }
        if (retailTest) {
            std::ifstream options(retailTestPath);
            std::string token, extra;
            if (!(options >> token) || token != "VCTASJP-RETAIL-TEST1" || options >> extra || !options.eof() ||
                !restoreCheckpointRng || importMovie || !driveTrace.empty() ||
                std::filesystem::exists(settingsPath) || !jp::Read(report.retailReplayHook))
                throw std::runtime_error("Retail replay test needs its own JP checkpoint session and replay trace.");
            retailTrace = RetailTestInputs();
            driveTrace = retailTrace;
        }
        if (std::filesystem::exists(draftPath)) {
            if (!importMovie)
                throw std::runtime_error("Staged draft input is missing");
            draft = ReadDraftOptions(draftPath);
        }
        retake = std::filesystem::exists(retakePath);
        if (batchFrames && (!importMovie || draft || (std::filesystem::exists(clockPreviewPath) && !retake) ||
                            std::filesystem::exists(clockTracePath)))
            throw std::runtime_error("Use batch playback with a saved JP movie or retake.");
        if (std::filesystem::exists(settingsPath)) {
            if (!restoreCheckpointRng || imported != (importMovie || resumeCheckpoint) || (importMovie && !driveTrace.empty()))
                throw std::runtime_error("JP movies require checkpoint RNG mode and a matching movie/checkpoint pair");
            movieSettings = ReadMovieSettings(settingsPath);
        } else if (importMovie) {
            throw std::runtime_error("Imported movie settings are missing");
        }
        if (imported) {
            checkpoint = ReadCheckpoint(importPath);
            if (!restoreCheckpointRng || (driveTrace.empty() && !importMovie && !resumeCheckpoint) || !checkpoint ||
                (resumeCheckpoint && !checkpoint->boundary.gameplayDigestValid) ||
                FingerprintSlot(slotPath) != checkpoint->slot)
                throw std::runtime_error("Imported checkpoint requires the matched slot, metadata, and playback inputs");
        }
        if (importMovie) {
            movieSettings->snapshot = checkpoint->slot;
            const auto boundedPreview = batchFrames || std::filesystem::exists(clockTracePath) ? 0U :
                ReadDiagnosticFrame(clockPreviewPath, jp::captureLimit);
            movie = LoadMovie(moviePath, *movieSettings, movieTrace, draft, report, batchFrames != 0, boundedPreview);
            if (retake)
                importedTimelineSnapshots = ReadTimelineSnapshots(directory, static_cast<LONG>(movie->frames.size()));
            if (!importedTimelineSnapshots.empty() && !batchFrames)
                batchFrames = jp::captureLimit;
            if (batchFrames)
                movieTrace.resize((std::min)(movie->frames.size(), static_cast<std::size_t>(batchFrames)));
            else
                driveTrace = movieTrace;
            if (draft && draft->previewFrame) {
                if (draft->previewFrame > driveTrace.size())
                    throw std::runtime_error("The requested preview frame is past the end of this draft");
                driveTrace = driveTrace.first(draft->previewFrame);
            }
        }
        if (std::filesystem::exists(clockTracePath)) {
            if (!movie || draft)
                throw std::runtime_error("Clock trace replay requires a saved JP movie");
            if (report.clockTraceFrames)
                throw std::runtime_error("This movie already carries its own timing. Launch it without -ClockTrace.");
            clockReference = *movie;
            LoadClockTrace(clockTracePath, *clockReference, report);
        }
        if (std::filesystem::exists(clockPreviewPath) &&
            !(batchFrames ? jp::HasRecordedClock(movie->settings.adapterSchema) : report.clockTraceFrames != 0))
            throw std::runtime_error("Movie previews need recorded timing or a matching -ClockTrace.");
        clockPreviewFrame = ReadDiagnosticFrame(clockPreviewPath, batchFrames ? movie->frames.size() : driveTrace.size());
        if (clockPreviewFrame) {
            if (!retake)
                (clockReference ? *clockReference : *movie).frames.resize(clockPreviewFrame);
            if (!batchFrames) {
                driveTrace = driveTrace.first(clockPreviewFrame);
                report.clockTraceFrames = static_cast<LONG>(clockPreviewFrame);
                if (report.missionAudioTraceFrames)
                    report.missionAudioTraceFrames = static_cast<LONG>(clockPreviewFrame);
                if (report.engineAudioTraceFrames)
                    report.engineAudioTraceFrames = static_cast<LONG>(clockPreviewFrame);
            }
        }
        report.previewWithoutBlur = std::filesystem::exists(blurPreviewPath);
        if (report.previewWithoutBlur) {
            std::ifstream options(blurPreviewPath);
            std::string token, extra;
            if (!clockPreviewFrame || !(options >> token) || token != "VCTASJP-PREVIEW-BLUR1" ||
                options >> extra || !options.eof() || options.bad())
                throw std::runtime_error("The motion blur diagnostic requires a timed movie preview.");
        }
        previewWithoutFade = std::filesystem::exists(fadePreviewPath);
        if (previewWithoutFade) {
            std::ifstream options(fadePreviewPath);
            std::string token, extra;
            if (!movieSettings || draft || (!driveTrace.empty() && !movie) ||
                !(options >> token) || token != "VCTASJP-PREVIEW-FADE1" ||
                options >> extra || !options.eof() || options.bad())
                throw std::runtime_error("The fade preview requires a manual recording or saved JP movie.");
        }
        if (retake) {
            std::ifstream options(retakePath);
            std::string token, extra;
            if (!movie || !clockPreviewFrame || clockPreviewFrame >= jp::authoringFrameLimit || clockReference ||
                !jp::HasMissionAudio(movie->settings.adapterSchema) || report.previewWithoutBlur ||
                !(options >> token) || token != "VCTASJP-RETAKE1" || options >> extra || !options.eof() || options.bad())
                throw std::runtime_error("A retake needs a movie with recorded timing and mission audio, and room for new frames.");
        }
        const bool manualRecording = movieSettings && !movie && driveTrace.empty();
        if (std::filesystem::exists(missionAudioClockPath)) {
            if (!retake && !manualRecording)
                throw std::runtime_error("The mission dialogue clock requires a retake or manual recording.");
            if (!report.missionAudioClockHook)
                throw std::runtime_error("Could not attach the JP dialogue stream-start hook at 005DA600.");
            if (report.missionAudioHooks != jp::missionAudioAllHooks)
                throw std::runtime_error("Could not attach all five JP mission audio script hooks.");
            if (!ReadMissionAudioClock(missionAudioClockPath, report.missionAudioClock))
                throw std::runtime_error("Invalid clip durations in mission-audio-clock.v1.");
            if (report.missionAudioClock.pauseStreams && !report.missionAudioStatusHook)
                throw std::runtime_error("Could not attach the JP dialogue stream status hook at 005DA6F6.");
        }
        const auto replayFrames = batchFrames ? movie->frames.size() : movie ? driveTrace.size() : 0;
        nativeDialogueFrom = ReadDiagnosticFrame(nativeDialoguePath, replayFrames);
        if (nativeDialogueFrom && (!batchFrames || retake || clockPreviewFrame || report.missionAudioClock.count ||
                                   !jp::HasMissionAudio(movie->settings.adapterSchema)))
            throw std::runtime_error("Native dialogue measurement requires batched playback of a timed mission-audio movie.");
        if (nativeDialogueFrom && replayFrames - (nativeDialogueFrom - 1) > batchFrames)
            throw std::runtime_error("The native dialogue measurement must fit in one batch. Increase -BatchFrames.");
        missionTrace = std::filesystem::exists(missionTracePath);
        if (missionTrace) {
            std::ifstream options(missionTracePath);
            std::string token, extra;
            if ((!movie && !manualRecording) || !(options >> token) || token != "VCTASJP-MISSION-TRACE1" ||
                options >> extra || !options.eof() || options.bad())
                throw std::runtime_error("Mission tracing requires a JP movie or manual recording.");
        }
        rngTraceFrame = ReadDiagnosticFrame(rngTracePath, manualRecording || retake ? jp::authoringFrameLimit : replayFrames);
        traceRngMismatch = std::filesystem::exists(rngMismatchPath);
        if (traceRngMismatch) {
            std::ifstream options(rngMismatchPath);
            std::string token, extra;
            if (!manualRecording || rngTraceFrame || !jp::Read(report.rngTraceInstalled) ||
                !(options >> token) || token != "VCTASJP-RNG-MISMATCH1" || options >> extra ||
                !options.eof() || options.bad())
                throw std::runtime_error("RNG mismatch tracing needs a manual recording and a working RNG probe.");
        }
        streamingIoLimit = ReadDiagnosticFrame(streamingIoPath, replayFrames);
        const auto streamingTraceFrame = ReadDiagnosticFrame(streamingTracePath, replayFrames);
        const auto streamingSampleFrame = ReadDiagnosticFrame(streamingSamplePath, replayFrames);
        const auto streamingCountdownFrame = ReadDiagnosticFrame(streamingCountdownPath, replayFrames);
        const auto streamingGate = ReadGateTargets(streamingGatePath, replayFrames);
        const auto streamModes = (streamingTraceFrame != 0) + (streamingSampleFrame != 0) +
                                 (streamingCountdownFrame != 0) + (streamingGate.frame != 0);
        if (batchFrames && ((!retake && rngTraceFrame) || streamModes || streamingIoLimit))
            throw std::runtime_error("Run streaming diagnostics and ordinary replay RNG diagnostics as a single pass.");
        if (streamModes > 1)
            throw std::runtime_error("Choose one streaming diagnostic mode.");
        if (streamingGate.frame)
            streaming = streamingGate;
        else if (streamingCountdownFrame)
            streaming = {streamingCountdownFrame, jp::PedStreamMode::Countdown};
        else if (streamingSampleFrame)
            streaming = {streamingSampleFrame, jp::PedStreamMode::Once};
        else if (streamingTraceFrame)
            streaming = {streamingTraceFrame, jp::PedStreamMode::Boundaries};
    } catch (const std::exception& failure) {
        std::fprintf(stderr, "%s\n", failure.what());
        return false;
    }
    const bool recordDrive = movieSettings && !movie && !driveTrace.empty();
    const bool recordManual = retake || (movieSettings && !movie && !recordDrive);
    report.movieRetailEnabled = false;
    if (recordManual || (movie && jp::HasRetailReplay(movie->settings.adapterSchema))) {
        const auto clips = directory / L"retail-clips";
        std::filesystem::create_directories(clips, error);
        if (error || !SetRetailPath(report.movieRetailPath, clips) ||
            std::strlen(report.movieRetailPath) + sizeof "\\0123456789abcdef.rep" > MAX_PATH ||
            !jp::Read(report.retailReplayHook)) {
            Note("Cannot initialize the retail replay clip directory or JP replay hook.");
            return false;
        }
        if (jp::Read(report.retailReplayFileHooks) != 3) {
            Note("Cannot initialize the JP retail replay file hooks.");
            return false;
        }
        report.movieRetailEnabled = true;
    }
    const bool confineCursor = std::filesystem::is_regular_file(directory / L"confine-cursor.v1", error);
    bool lockStepCursor = std::filesystem::is_regular_file(directory / L"lock-step-cursor.v1", error);
    if (lockStepCursor && !RegisterHotKey(nullptr, cursorLockKey, MOD_CONTROL | MOD_ALT | MOD_NOREPEAT, VK_INSERT)) {
        Note("Frame-step cursor lock unavailable. Ctrl+Alt+Insert is already in use.");
        lockStepCursor = false;
    }
    report.rebaseCheckpointDirectory = imported &&
        std::filesystem::is_regular_file(directory / L"rebase-checkpoint-directory.v1", error);
    CursorConfinement cursorConfinement;
    if (startFrozen && !recordManual) {
        Note("The frozen opening requires manual movie settings in the run directory.");
        return false;
    }
    report.traceAutomobilePhysics = retake;
    report.traceMissionScripts = missionTrace;
    if (preciseMouse && !recordManual) {
        std::fputs("Precise mouse input requires a manual recording session.\n", stderr);
        return false;
    }
    for (const auto& hotkey : sessionKeys) {
        if (!RegisterHotKey(nullptr, hotkey.id, MOD_NOREPEAT, hotkey.key)) {
            UnregisterKeys();
            std::fputs("Could not register the TAS session keys. Close software using F4, F8 or F10.\n", stderr);
            return false;
        }
    }
    const bool canRewind = recordManual && RegisterHotKey(nullptr, rewindKey, MOD_NOREPEAT, VK_F11);
    if (recordManual && !canRewind)
        std::fprintf(stderr, "Could not register F11 for rewind (Windows error %lu).\n", GetLastError());
    const bool canSaveDriveCheckpoint = canRewind && restoreCheckpointRng &&
        RegisterHotKey(nullptr, saveDriveCheckpointKey, MOD_CONTROL | MOD_NOREPEAT, VK_F4);
    const bool canRewindDriveCheckpoint = canSaveDriveCheckpoint &&
        RegisterHotKey(nullptr, rewindDriveCheckpointKey, MOD_CONTROL | MOD_NOREPEAT, VK_F11);
    if (canSaveDriveCheckpoint && !canRewindDriveCheckpoint)
        UnregisterHotKey(nullptr, saveDriveCheckpointKey);
    const bool canSeek = recordManual && restoreCheckpointRng &&
        RegisterHotKey(nullptr, seekKey, MOD_CONTROL | MOD_NOREPEAT, VK_F8);
    if (recordManual && restoreCheckpointRng && !canSeek)
        std::fprintf(stderr, "Could not register Ctrl+F8 for seeking (Windows error %lu).\n", GetLastError());
    bool gameFocused = GetForegroundWindow() == window;
    bool canToggleMouse = false;
    bool canRecordContinuously = false;
    const bool repeatStep = report.missionAudioClock.count != 0;
    if (gameFocused)
        RegisterFrameKeys(recordManual, repeatStep, canToggleMouse, canRecordContinuously);
    bool queuedMouse = preciseMouse && RegisterMouseKeys();
    InterlockedExchange(&report.controlCursor, 0);
    InterlockedExchange(&report.controlParked, 0);
    InterlockedExchange(&report.controlInterrupted, 0);
    InterlockedExchange(&report.controlContinuousEpoch, 0);
    InterlockedExchange(&report.controlRestorePending, jp::RestoreIdle);
    InterlockedExchange(&report.controlForceSample, 0);
    InterlockedExchange(&report.controlRecordKeys, 0);
    InterlockedExchange(&report.controlKeyOverflow, 0);
    report.controlTraceRng = false;
    InterlockedExchange(&report.previewWithoutFade, previewWithoutFade ? 1 : 0);
    InterlockedExchange(&report.commandDeadline, static_cast<LONG>(GetTickCount() + 2000));
    InterlockedExchange(&report.controlActive, 1);
    if (startFrozen)
        Note("Control attached at the frozen opening. Use Record from here or Set start in the timeline.");
    else
        Note("Control attached in run mode. In gameplay use Page Up replay recorded step, Insert freeze/run, "
             "Page Down step, F4 then F5 save slot 1, F8 then F9 load slot 1, F10 finish.");
    if (confineCursor)
        Note("TAS cursor confinement enabled for focused play and continuous recording.");
    if (lockStepCursor)
        Note("Frame-step cursor lock enabled. Ctrl+Alt+Insert releases or locks the mouse.");
    Note(restoreCheckpointRng ? "Checkpoint RNG mode enabled for slot 1." : "Checkpoint RNG observation mode.");
    if (movie || recordManual || recordDrive)
        std::printf("mission audio hooks=%02x engine audio hook=%u\n", report.missionAudioHooks,
                    static_cast<unsigned>(report.engineAudioHook));
    if (draft && draft->previewFrame)
        std::printf("Draft loaded. Restore the checkpoint to preview frame %u.\n", draft->previewFrame);
    else if (draft)
        Note("Draft loaded. Restore the checkpoint once to capture and again to verify and export.");
    else if (clockPreviewFrame)
        std::printf("Clock preview loaded. Restore the checkpoint to play to frame %u.\n", clockPreviewFrame);
    else if (clockReference)
        std::printf("Clock trace loaded frames=%zu. Restore the checkpoint to compare with the reference drive.\n",
                    clockReference->frames.size());
    else if (movie)
        std::printf("Movie loaded frames=%zu clock=%s audio=%s. Restore the checkpoint to verify it.\n",
                    movie->frames.size(), jp::HasRecordedClock(movie->settings.adapterSchema) ? "recorded" : "retail",
                    jp::HasMissionAudio(movie->settings.adapterSchema) ? "recorded" : "retail");
    else if (recordDrive)
        Note("Driving movie enabled. Save and restore a checkpoint to record a pass, then press F10 to export.");
    else if (movieSettings)
        Note("Movie recording enabled. Save a checkpoint, step through inputs, and press F10 to export.");
    else if (retailTest)
        Note(imported ? "Retail replay test enabled. Load the imported checkpoint for a 53-step pass." :
                        "Retail replay test enabled. Save a checkpoint and load it twice. Each pass runs 53 steps.");
    else if (!driveTrace.empty())
        Note("Driving test enabled. Each verified checkpoint load starts one 1000-frame pass.");
    if (canRewind)
        Note("While frozen in a manual recording, press F11 then F9 to rewind one frame.");
    if (canRewindDriveCheckpoint)
        Note("In slots 2 through 10, use F4 then F5 to mark a frame, F8 then F9 to jump to it, or F11 then F9 to rewind.");
    if (canSeek)
        Note("To seek, choose a frame in the timeline or set it with seek-jp.ps1 and Ctrl+F8.");
    if (recordManual)
        Note(queuedMouse ? "Mouse mode: queued." : "Mouse mode: live.");
    if (recordManual)
        Note("Ctrl+Insert switches mouse mode. Home starts or freezes 30 FPS recording. Page Down steps once and freezes.");
    Note(jp::Read(report.retailReplayHook) ? "Retail replay trace ready." : "Retail replay trace unavailable.");
    Note(jp::Read(report.cutsceneHookMask) == 3 ? "Cutscene skip indicator ready." : "Cutscene skip indicator unavailable.");
    if (checkpoint)
        Note("Imported checkpoint ready. Enter gameplay, freeze with Insert, then use F8 and F9.");
    if (missionTrace)
        Note("Mission script trace requested. Read the gameplay log after playback.");
    if (batchFrames)
        std::printf("Movie batch limit=%u. One checkpoint load starts the complete replay.\n", batchFrames);
    if (nativeDialogueFrom)
        std::printf("Native dialogue measurement starts at frame %u after verification of the lead-in.\n", nativeDialogueFrom);
    if (repeatStep)
        std::printf("Mission dialogue clock ready clips=%u\n", report.missionAudioClock.count);
    if (rngTraceFrame)
        std::printf("Replay RNG trace armed for frame %u.\n", rngTraceFrame);
    if (streamingIoLimit)
        std::printf("Streaming I/O trace armed through frame %u.\n", streamingIoLimit);
    if (streaming.mode == jp::PedStreamMode::Gate) {
        std::printf("Streaming gate trace armed for frame %u", streaming.frame);
        if (streaming.secondFrame)
            std::printf(" and frame %u", streaming.secondFrame);
        std::puts(".");
    } else if (streaming.mode == jp::PedStreamMode::Countdown)
        std::printf("Streaming countdown trace armed through frame %u.\n",
                    (std::min)(streaming.frame + 2, static_cast<unsigned>(driveTrace.size())));
    else if (streaming.mode == jp::PedStreamMode::Once)
        std::printf("Streaming sample armed for frame %u.\n", streaming.frame);
    else if (streaming.frame)
        std::printf("Streaming boundary trace armed around frame %u.\n", streaming.frame);
    Pending pending = None;
    jp::ControlBoundary requested{};
    std::streamoff providerOffset = 0;
    ULONGLONG deadline = 0;
    LONG traceBegin = 0;
    bool reportedPark = false;
    bool quit = false;
    bool passed = true;
    bool restoreInputsMatched = false;
    unsigned steps = 0, saves = 0, loads = 0;
    unsigned replayed = 0, replayDifferences = 0;
    unsigned drivePass = 0, completedDrives = 0, rewindPass = 0;
    LONG batchOffset = 0;
    LONG rewindOffset = 0;
    const auto nativeDialogue = [&] {
        return nativeDialogueFrom && static_cast<unsigned>(batchOffset) >= nativeDialogueFrom - 1;
    };
    const auto armPlayback = [&](const jp::ControlBoundary& start, DWORD count) {
        requested = start;
        deadline = GetTickCount64() + jp::PlaybackBudget(count) + 500;
        std::fflush(stdout);
        InterlockedExchange(&report.controlParked, 0);
        InterlockedExchange(&report.command, jp::Playback);
    };
    const auto startMovieBatch = [&](const jp::ControlBoundary& start) {
        const auto offset = static_cast<std::size_t>(batchOffset);
        // Park before loading the first measured clip so wall time never advances it between batches.
        const auto total = retake ? clockPreviewFrame : movie->frames.size();
        const auto count = jp::MovieBatchSize(total, offset, movieTrace.size(),
                                              nativeDialogueFrom ? nativeDialogueFrom - 1 : 0);
        PrepareMovieBatch(report, *movie, std::span(movieTrace).first(count), offset);
        if (retake && rngTraceFrame > offset && rngTraceFrame <= offset + count)
            report.playbackRng.frame = static_cast<unsigned>(rngTraceFrame - offset);
        if (nativeDialogue()) {
            report.missionAudioTraceFrames = 0;
            report.engineAudioTraceFrames = 0;
        }
        std::printf("movie batch started pass=%u frames=%zu-%zu cursor=%ld clockRemainder=%lu\n",
                    drivePass, offset + 1, offset + count, start.cursor, start.clockRemainder);
        armPlayback(start, static_cast<DWORD>(count));
    };
    Timeline timeline;
    jp::InputStates retakeInput{};
    bool restoredCheckpoint = false;
    bool movieReplayPreview = false;
    std::optional<LONG> movieNextCursor;
    std::optional<LONG> restoreHintCursor;
    std::optional<LONG> rewindFrames;
    bool seeking = false;
    bool rewindAlternate = false;
    std::array<bool, checkpointSlotCount> checkpointAlternate{};
    unsigned operationSlot = 1;
    unsigned selectedSlot = 1;
    std::streamoff slotLogOffset = 0;
    ULONGLONG nextSlotRefresh = 0;
    std::optional<bool> slotHasFile;
    LONG rewindStart = 0;
    std::optional<ContinuousRecording> continuous;
    std::optional<TimelineReview> review;
    std::optional<TimelineRequest> timelineOperation;
    std::optional<unsigned> timelineSaveSlot;
    // Imported runs seed a disk-only provider slot at startup. Never save over
    // it with F5, which would cause the provider to pin graphics for that slot.
    // A staged slot was enumerated by the provider at launch and is reserved for archive loads.
    const bool haveArchiveSlot = !importedTimelineSnapshots.empty();
    const bool diskCheckpointLoads = std::filesystem::is_regular_file(directory / L"disk-checkpoint-loads.v1");
    // The provider pins graphics per live save slot. In disk mode keep one
    // writable retry slot and keep the rest of the timeline in the archive.
    const unsigned diskSaveSlot = haveArchiveSlot ? 3u : 2u;
    bool startRetakeFromSnapshot = haveArchiveSlot && retake;
    std::optional<bool> boundaryTake;
    std::optional<unsigned> expectedSlot;
    ULONGLONG slotDeadline = 0;
    unsigned slotRetryCount = 0;
    bool timelineLoadRequested = false;
    std::optional<bool> exportTake;
    ProviderKey providerKey;
    bool waitForPageDownRelease = false;
    HANDLE recordingTimer = recordManual ? CreateWaitableTimerExW(nullptr, nullptr,
        CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE) : nullptr;
    const auto requestRecordingStop = [&](const char* reason, bool needsRestore) {
        if (continuous) {
            if (!continuous->stopReason)
                continuous->stopReason = reason;
            continuous->needsRestore |= needsRestore;
        }
    };
    const auto startRewindBatch = [&](const jp::ControlBoundary& start) {
        const auto count = (std::min)(static_cast<LONG>(jp::captureLimit), *rewindFrames - rewindOffset);
        if (!PrepareRewindBatch(report, timeline, rewindOffset, count, rngTraceFrame, traceRngMismatch, rewindAlternate))
            return false;
        if (rewindStart || *rewindFrames > static_cast<LONG>(jp::captureLimit))
            std::printf("rewind batch started pass=%u frames=%ld-%ld cursor=%ld clockRemainder=%lu\n",
                        rewindPass, rewindOffset + 1, rewindOffset + count, start.cursor, start.clockRemainder);
        else
            std::printf("rewind replaying %ld frames\n", count);
        armPlayback(start, static_cast<DWORD>(count));
        return true;
    };
    int mouseX = 0, mouseY = 0;
    std::optional<ControlHud> hud;
    std::optional<TimelineWindow> timelineWindow;
    std::optional<TelemetryHud> telemetryHud;
    bool showDesktopTools = true;
    TasWindowPlacement desktopTools;
    if (recordManual) {
        hud.emplace();
        telemetryHud.emplace();
        InterlockedExchange(&report.liveTelemetryEnabled, 1);
        timelineWindow.emplace(window);
        if (!timelineWindow->Available()) {
            timelineWindow.reset();
            Note("Timeline window unavailable. Use the controls window and seek-jp.ps1.");
        }
        if (RegisterHotKey(nullptr, timelineKey, MOD_CONTROL | MOD_NOREPEAT, VK_F10))
            Note("Ctrl+F10 shows or hides the desktop TAS windows.");
    }
    jp::LiveTelemetry telemetry{};
    jp::ShotCadence shotCadence;
    std::uint32_t lastAmmoSpent = 0;
    std::optional<HudFrameInput> hudInput;
    std::optional<LONG> loggedMemoryCursor;
    const auto armStep = [&](const jp::ControlBoundary& from, bool replaying, bool previewStep) {
        if (!replaying) {
            report.controlRetailClip = checkpoint && from.cursor > checkpoint->boundary.cursor ?
                timeline.RetailClipAt(static_cast<std::size_t>(from.cursor - checkpoint->boundary.cursor)) : 0;
            restoredCheckpoint = false;
            if (continuous) {
                report.controlMouse = {};
            } else {
                report.controlMouse = {mouseX, mouseY, queuedMouse};
                mouseX = mouseY = 0;
            }
        }
        requested = from;
        const auto movieFrame = checkpoint ? from.cursor - checkpoint->boundary.cursor + 1 : 0;
        report.controlTraceRng = recordManual && !previewStep && movieFrame > 0 &&
            (traceRngMismatch || movieFrame == static_cast<LONG>(rngTraceFrame));
        if (report.controlTraceRng) {
            report.playbackRng = {};
            report.playbackRng.frame = static_cast<unsigned>(movieFrame);
        }
        lastAmmoSpent = 0;
        // Invalidate the pre-step sample before the game accepts the step.
        InterlockedExchange(&report.controlParked, 0);
        pending = replaying ? ReplayStep : Step;
        deadline = GetTickCount64() + 2500;
        InterlockedExchange(&report.command, replaying ? jp::RecordedStep : jp::ClockStep);
    };
    const auto frameInput = [](LONG frame, const auto& sample) {
        return HudFrameInput{frame, jp::KeyboardText(sample.input, jp::KeyChange::Held),
            jp::KeyboardText(sample.input, jp::KeyChange::Pressed), jp::MouseText(sample.input.mouseNew),
            jp::KeyboardEventsText(sample.keyboardEvents)};
    };
    const auto showInput = [&](LONG frame, const auto& sample) { hudInput = frameInput(frame, sample); };
    const auto beginRetake = [&](LONG frames, const jp::ControlBoundary& boundary, const jp::InputStates& input) {
        try {
            AppendRetakeRemainder(timeline, *movie);
        } catch (const std::exception& failure) {
            std::printf("Retake could not open the rest of the source take: %s\n", failure.what());
            if (timelineWindow)
                timelineWindow->Notice(ui::Text(L"Could not open the rest of this take.", L"无法打开此版本的剩余帧。"));
            return false;
        }
        if (!checkpoint->importedInput || *checkpoint->importedInput == FingerprintInput(input))
            checkpoint->boundary.input = input;
        movie.reset();
        batchFrames = 0;
        driveTrace = {};
        timeline.originalCheckpoints = ReadTimelineCheckpoints(directory, timeline.original.size());
        timeline.originalSnapshots = importedTimelineSnapshots;
        for (const auto& point : timeline.originalSnapshots)
            timeline.originalCheckpoints.insert(point.first);
        movieNextCursor = boundary.cursor;
        boundaryTake = false;
        movieReplayPreview = false;
        InterlockedExchange(&report.controlRecordKeys, 1);
        if (timelineWindow)
            timelineWindow->FollowCurrent();
        if (frames)
            showInput(frames, timeline.original[static_cast<std::size_t>(frames) - 1].sample);
        std::printf("retake ready at frame %ld. Hold your gameplay input and press Page Down to record.\n", frames);
        std::fflush(stdout);
        return true;
    };
    const auto fillReplayStep = [&](const jp::RecordedFrame& sample) {
        report.controlReplayInput = sample.input;
        report.controlReplayWorldInput = sample.worldInput;
        report.controlReplayKeys = sample.keyboardEvents;
        report.controlReplayClock = sample.clock;
        report.controlReplayAudio = sample.MissionAudio();
        report.controlReplayEngineAudio = sample.engineAudio;
        report.controlReplayRetail = sample.retail;
        report.controlReplayBudget = sample.budget;
    };
    const auto checkpointFrames = [&](std::optional<bool> alternate = std::nullopt) {
        CheckpointFrames frames{};
        if (checkpoint) {
            for (std::size_t i = 0; i < checkpoints.size(); ++i) {
                if (!checkpoints[i])
                    continue;
                const auto frame = checkpoints[i]->boundary.cursor - checkpoint->boundary.cursor;
                if (!alternate || checkpointAlternate[i] == *alternate || timeline.SharedBoundary(frame))
                    frames[i] = frame;
            }
        }
        return frames;
    };
    const auto boundaryMatchesTake = [&](const jp::ControlBoundary& boundary, bool alternate) {
        return checkpoint && movieNextCursor == boundary.cursor &&
            (boundaryTake.value_or(timeline.branching) == alternate ||
             timeline.SharedBoundary(boundary.cursor - checkpoint->boundary.cursor));
    };
    const auto allowCheckpointFileIO = [&] {
        // Hashing and staging large snapshots can block this controller loop
        // for longer than its normal two-second heartbeat.
        InterlockedExchange(&report.commandDeadline, static_cast<LONG>(GetTickCount() + 20'000));
    };
    const auto selectTimelineSlot = [&](LONG target, unsigned preferred, bool alternate) {
        auto frames = checkpointFrames();
        const auto& snapshots = movie ? importedTimelineSnapshots : timeline.Snapshots(alternate);
        for (std::size_t i = 1; i < frames.size(); ++i) {
            if (!frames[i])
                continue;
            const auto frame = *frames[i];
            const bool reservedSlot = haveArchiveSlot && i == 1;
            if (!reservedSlot && (timeline.SharedBoundary(frame) || alternate == checkpointAlternate[i]))
                continue;
            const auto archived = snapshots.find(frame);
            if (archived == snapshots.end() || archived->second != checkpoints[i]->slot)
                frames[i].reset();
        }
        auto slot = SeekSlot(target, frames, preferred);
        if (slot != 1)
            allowCheckpointFileIO();
        while (slot != 1 && FingerprintSlot(CheckpointPath(directory, slot)) != checkpoints[slot - 1]->slot) {
            checkpoints[slot - 1].reset();
            frames[slot - 1].reset();
            slot = SeekSlot(target, frames, preferred);
            if (slot != 1)
                allowCheckpointFileIO();
        }
        for (auto point = snapshots.upper_bound(target); point != snapshots.begin();) {
            --point;
            if (point->first <= frames[slot - 1].value_or(0))
                break;
            if (!haveArchiveSlot && !diskCheckpointLoads)
                break;
            // The provider only loads slots it saw at launch or previously saved.
            // With ForceRecreate, an occupied slot can hold an archive without using its old GPU cache.
            unsigned archiveSlot = 2;
            if (!haveArchiveSlot) {
                archiveSlot = 0;
                for (unsigned i = 1; i < checkpoints.size(); ++i) {
                    if (checkpoints[i] && (!archiveSlot ||
                        checkpoints[i]->boundary.cursor < checkpoints[archiveSlot - 1]->boundary.cursor))
                        archiveSlot = i + 1;
                }
                if (!archiveSlot)
                    break;
            }
            allowCheckpointFileIO();
            const auto stored = ReadTimelineSnapshot(directory, point->first, point->second, checkpoint->boundary.cursor);
            if (!stored || !CopyCheckpointFile(TimelineSnapshotPath(directory, point->second), CheckpointPath(directory, archiveSlot))) {
                std::printf("Archived checkpoint unavailable at movieFrame=%ld; trying an earlier checkpoint.\n", point->first);
                continue;
            }
            checkpoints[archiveSlot - 1] = stored;
            checkpointAlternate[archiveSlot - 1] = alternate;
            std::printf("archived checkpoint staged slot=%u movieFrame=%ld\n", archiveSlot, point->first);
            return archiveSlot;
        }
        return slot;
    };
    const auto expireCheckpointsAfter = [&](LONG cursor) {
        for (unsigned i = 1; i < checkpoints.size(); ++i) {
            if (checkpoints[i] && checkpoints[i]->boundary.cursor > cursor) {
                checkpoints[i].reset();
                std::printf("Drive checkpoint expired slot=%u because the earlier timeline changed.\n", i + 1);
            }
        }
        std::fflush(stdout);
    };
    const auto positionTimeline = [&](const jp::ControlBoundary& target, const char* result, bool alternate) {
        const auto frame = target.cursor - checkpoint->boundary.cursor;
        movieNextCursor = target.cursor;
        boundaryTake = alternate;
        restoredCheckpoint = true;
        movieReplayPreview = false;
        if (timelineWindow)
            timelineWindow->FollowCurrent();
        if (frame) {
            const auto* entry = timeline.FrameAt(static_cast<std::size_t>(frame - 1), alternate);
            if (entry)
                showInput(frame, entry->sample);
            if (entry && entry->weapon == target.player.weapon) {
                shotCadence = entry->cadence;
                lastAmmoSpent = entry->ammoSpent;
            }
        }
        PrintBoundary(result, target);
        PrintGameplayTelemetry(target, lastAmmoSpent, shotCadence.Timing());
        MessageBeep(MB_OK);
    };
    const auto finishRewind = [&](const jp::ControlBoundary& target) {
        if (seeking)
            std::printf("timeline seek complete slot=%u movieFrame=%ld replayedFrames=%ld\n",
                        operationSlot, *rewindFrames, *rewindFrames - rewindStart);
        positionTimeline(target, seeking ? "seek complete" : "rewind complete", rewindAlternate);
    };
    const auto beginRecording = [&](const jp::ControlBoundary& start) {
        const auto frame = start.cursor - checkpoint->boundary.cursor;
        continuous = ContinuousRecording{RecordingClock::now(), frame, frame, start.timerFrame,
                                         start.milliseconds, start.clockRemainder};
        InterlockedIncrement(&report.controlContinuousEpoch);
        std::printf("continuous recording started movieFrame=%ld targetFps=30 mouse=live\n", frame);
        std::fflush(stdout);
    };
    const auto cancelTimelineOperation = [&](std::wstring message) {
        timelineOperation.reset();
        timelineSaveSlot.reset();
        expectedSlot.reset();
        timelineLoadRequested = false;
        if (timelineWindow)
            timelineWindow->Notice(std::move(message));
    };
    LONG observedInterruptions = 0;
    LONG observedClockRejected = jp::Read(report.clockRejected);
    LONG observedKeyboardOverflow = jp::Read(report.controlKeyOverflow);
    LONG replayEventsLogged = 0;
    LONG acceptedCutscene = 0;
    LONG fadeDraws = 0;
    LONG fadeWorldFrames = 0;
    bool fadeHookReported = false;
    auto previousCutscene = jp::CutsceneSkip::Inactive;
    const auto windowOptionsDeadline = GetTickCount64() + 30'000;
    ULONGLONG nextWindowCheck = 0;
    ULONGLONG windowReadyAt = 0, windowSettleAt = 0;
    unsigned windowAttempts = 0;
    while (!quit && IsWindow(window) && jp::Read(report.controlActive) &&
           (!gameProcess || WaitForSingleObject(gameProcess.get(), 0) != WAIT_OBJECT_0)) {
        // An update awaiting acknowledgement already counts as the requested step.
        const bool continuousStepPending = continuous && pending == Step;
        const auto continuousFrameBeforePoll = continuous ? std::optional{continuous->lastFrame} : std::nullopt;
        InterlockedExchange(&report.commandDeadline, static_cast<LONG>(GetTickCount() + 2000));
        if (windowOptions && GetTickCount64() >= nextWindowCheck) {
            const auto now = GetTickCount64();
            nextWindowCheck = now + 100;
            // The provider reapplies its geometry on startup device resets.
            if (const auto windowed = jp::Read(report.frontendCalls) ? ReadGamePresentation(log) : std::nullopt) {
                if (!*windowed) {
                    Note("Game window placement requires windowed presentation.");
                    windowOptions.reset();
                } else {
                    if (!windowReadyAt) {
                        windowReadyAt = now + 500;
                        windowSettleAt = now + 4000;
                    }
                    if (now >= windowReadyAt && (!windowAttempts || !GameWindowMatches(window, *windowOptions))) {
                        if (!windowOptions->sspWindowed && windowOptions->style == GameWindowStyle::Framed &&
                            !HasGameTitleBar(window)) {
                            // Keep the provider's borderless fallback for an oversized window.
                            Note("The savestate provider started without a title bar. Keeping borderless at this resolution.");
                            windowOptions->style = GameWindowStyle::Default;
                        }
                        ++windowAttempts;
                        if (windowAttempts > 3 || !ApplyGameWindowOptions(window, *windowOptions)) {
                            Note("Could not apply the game window settings.");
                            windowOptions.reset();
                        }
                        windowReadyAt = now + 500;
                    }
                    if (windowOptions && now >= windowSettleAt && GameWindowMatches(window, *windowOptions)) {
                        Note("Game window settings applied.");
                        windowOptions.reset();
                    }
                }
            } else if (now >= windowOptionsDeadline) {
                Note("Game window placement could not find a ready display device.");
                windowOptions.reset();
            }
        }
        const bool focused = GetForegroundWindow() == window;
        providerKey.Poll(GetTickCount64(), focused);
        if (focused != gameFocused) {
            gameFocused = focused;
            if (focused)
                RegisterFrameKeys(recordManual, repeatStep, canToggleMouse, canRecordContinuously);
            else {
                cursorConfinement.Update(window, false);
                UnregisterFrameKeys();
                requestRecordingStop("focus changed", true);
                if (review)
                    review->stop = true;
                if (timelineOperation)
                    cancelTimelineOperation(ui::Text(L"Game lost focus. Retry the timeline action.", L"游戏失去焦点，请重试时间轴操作。"));
            }
        }
        PrintRetailReplayEvents(report, replayEventsLogged);
        const auto fadeHooks = jp::Read(report.previewFadeHooks);
        if (!fadeHookReported && fadeHooks) {
            fadeHookReported = true;
            Note(fadeHooks == 1 ? "Fade preview hooks ready." :
                "Fade preview unavailable. JP render sites did not match.");
        }
        const auto draws = jp::Read(report.previewFadeDraws);
        const auto worldFrames = jp::Read(report.previewFadeWorldFrames);
        if (draws != fadeDraws || worldFrames != fadeWorldFrames) {
            fadeDraws = draws;
            fadeWorldFrames = worldFrames;
            std::printf("fade preview overlays=%ld fullyBlackWorldFrames=%ld\n", fadeDraws, fadeWorldFrames);
            std::fflush(stdout);
        }
        const auto cutscene = static_cast<jp::CutsceneSkip>(jp::Read(report.cutsceneSkip));
        if (cutscene != previousCutscene) {
            previousCutscene = cutscene;
            std::printf("cutscene skip state=%s frame=%ld lastGateFrame=%ld\n",
                        CutsceneStateName(cutscene), jp::Read(report.cutsceneSampleFrame), jp::Read(report.cutsceneGateFrame));
            std::fflush(stdout);
        }
        const auto skippedCutscenes = jp::Read(report.cutsceneAcceptedCount);
        if (skippedCutscenes != acceptedCutscene) {
            acceptedCutscene = skippedCutscenes;
            std::printf("cutscene skip input accepted frame=%ld count=%ld\n",
                        jp::Read(report.cutsceneAcceptedFrame), acceptedCutscene);
            std::fflush(stdout);
        }
        const auto boundary = Parked(report);
        const auto interruptions = jp::Read(report.controlInterrupted);
        const auto clockRejected = jp::Read(report.clockRejected);
        const auto keyboardOverflow = jp::Read(report.controlKeyOverflow);
        if (keyboardOverflow != observedKeyboardOverflow) {
            observedKeyboardOverflow = keyboardOverflow;
            Note("Step canceled. The 128-event keyboard queue was cleared. Enter the keys in smaller groups.");
            pending = None;
            reportedPark = false;
            requestRecordingStop("keyboard event overflow", true);
            if (review) {
                review->stop = true;
                movieNextCursor.reset();
            }
        }
        if (interruptions != observedInterruptions) {
            observedInterruptions = interruptions;
            if (IsStep(pending)) {
                Note("Step canceled during focus or menu transition. Return to gameplay and try again.");
                movieNextCursor.reset();
                shotCadence = {};
                pending = None;
                reportedPark = false;
                requestRecordingStop("menu or focus transition", true);
                if (review)
                    review->stop = true;
            }
        }
        if (clockRejected != observedClockRejected) {
            observedClockRejected = clockRejected;
            if (IsStep(pending)) {
                Note("Step canceled because the JP gameplay clock is unavailable. Press Insert to run in gameplay before freezing again.");
                movieNextCursor.reset();
                shotCadence = {};
                pending = None;
                reportedPark = false;
                requestRecordingStop("game clock unavailable", true);
                if (review)
                    review->stop = true;
            }
        }
        if (boundary && !reportedPark && pending == None && !continuous) {
            PrintBoundary("frozen", *boundary);
            if (recordManual)
                PrintGameplayTelemetry(*boundary, 0);
            reportedPark = true;
        }
        if (pending != None && GetTickCount64() >= deadline) {
            Note(pending == AwaitCursor ? "The game did not acknowledge the restored cursor." :
                 pending == Drive ? "The driving pass timed out. Load the checkpoint again to retry." :
                 pending == Rewind ? "Rewind timed out. Restore the checkpoint to continue." :
                 "Operation timed out. Control is frozen; check the provider log before retrying.");
            if (pending == AwaitCursor)
                InterlockedCompareExchange(&report.controlRestorePending, jp::RestoreIdle, jp::RestoreQueued);
            if (IsStep(pending)) {
                movieNextCursor.reset();
                shotCadence = {};
                requestRecordingStop("update timed out", true);
                if (review)
                    review->stop = true;
            }
            if (!IsStep(pending) && pending != AwaitCursor && pending != Drive && pending != Rewind)
                FinishRngInterval(report, "timeout", traceBegin, requested, nullptr, nullptr);
            InterlockedExchange(&report.controlForceSample, 0);
            InterlockedExchange(&report.command, jp::Freeze);
            if (pending == Drive)
                InterlockedCompareExchange(&report.rngTraceActive, jp::RngTraceOff, jp::RngTracePlayback);
            if (seeking && timelineWindow)
                timelineWindow->Notice(ui::Text(L"Seek timed out. Check the control log before retrying.", L"跳转超时。请查看控制日志后重试。"));
            pending = None;
            if (timelineOperation)
                cancelTimelineOperation(ui::Text(L"Timeline action timed out. Check the control log.", L"时间轴操作超时，请查看控制日志。"));
            passed = false;
        }
        const bool driveReady = pending == Drive && (jp::Read(report.playbackError) ||
                                                      (jp::Read(report.playbackDone) && boundary));
        if (driveReady && replayingControlTrace) {
            const auto count = jp::Read(report.playbackCount);
            const bool advanced = AdvancedFrames(requested, boundary, count, report.playbackExtraTimerTicks);
            std::printf("control trace batch offset=%zu frames=%ld advanced=%d error=%ld\n",
                        controlTraceOffset, count, advanced ? 1 : 0, jp::Read(report.playbackError));
            std::fflush(stdout);
            bool ok = advanced && count > 0;
            if (ok) {
                ok = AppendControlTraceBatch(timeline, report, count, controlTraceStart, controlTraceOffset);
                controlTraceOffset += static_cast<std::size_t>(count);
            }
            if (!ok) {
                passed = false;
                pending = None;
                replayingControlTrace = false;
                Note("Control trace replay failed. Check the control log.");
            } else if (controlTraceOffset < controlTrace.size()) {
                const auto remaining = controlTrace.size() - controlTraceOffset;
                const auto next = (std::min)(remaining, static_cast<std::size_t>(jp::captureLimit));
                PreparePlayback(report, std::span(controlTrace).subspan(controlTraceOffset, next), -1);
                armPlayback(*boundary, static_cast<DWORD>(next));
            } else {
                pending = None;
                replayingControlTrace = false;
                const auto endFrame = controlTraceStart + static_cast<LONG>(controlTrace.size());
                std::printf("control trace replay complete frames=%zu\n", controlTrace.size());
                std::fflush(stdout);
                passed = beginRetake(endFrame, *boundary, retakeInput) && passed;
                if (passed)
                    boundaryTake = true;
            }
            continue;
        }
        if (driveReady && batchFrames) {
            const auto count = jp::Read(report.playbackCount);
            const auto total = retake ? static_cast<LONG>(clockPreviewFrame) : static_cast<LONG>(movie->frames.size());
            PrintPlaybackTimer(report, batchOffset);
            PrintPlaybackAudio(report, batchOffset);
            if (retake && report.playbackRng.frame)
                PrintFrameRng(report.playbackRng, drivePass, "retake", false, static_cast<unsigned>(batchOffset));
            const bool saved = SaveDriveLog(directory, report, *checkpoint, drivePass, restoreCheckpointRng,
                                            false, batchOffset, total);
            bool succeeded = saved && AdvancedFrames(requested, boundary, count, report.playbackExtraTimerTicks);
            if (succeeded && !nativeDialogue()) {
                if (jp::Read(report.constantRng)) {
                    // Constant-RNG mode reseeds the game generator, so the
                    // recorded digests cannot match by design. Keep replaying so
                    // the run still logs its per-frame world hashes for a
                    // determinism comparison between sessions.
                    std::printf("constant rng: verification skipped frames=%ld-%ld\n",
                                batchOffset + 1, batchOffset + count);
                } else {
                    const auto expected = std::span(movie->frames).subspan(batchOffset, count);
                    const auto actual = CaptureDriveMovie(report, movie->settings, count);
                    std::ostringstream comparison;
                    succeeded = tas::CompareFrames(comparison, expected, actual.frames, batchOffset + 1);
                    std::printf("movie batch verification frames=%ld-%ld: %s",
                                batchOffset + 1, batchOffset + count, comparison.str().c_str());
                }
                if (succeeded && retake && !AppendRetakePrefix(timeline, report, count)) {
                    Note("The verified prefix is missing clock, audio, or RNG samples needed for a retake.");
                    succeeded = false;
                }
            }
            const auto played = batchOffset + jp::Read(report.played);
            if (succeeded && played < total) {
                batchOffset = played;
                startMovieBatch(*boundary);
                continue;
            }
            if (succeeded) {
                if (nativeDialogueFrom)
                    std::printf("native dialogue measurement complete: verified prefix=%u measured frames=%u-%ld\n",
                                nativeDialogueFrom - 1, nativeDialogueFrom, played);
                else if (retake && operationSlot != 1) {
                    const auto start = checkpoints[operationSlot - 1]->boundary.cursor - checkpoint->boundary.cursor;
                    std::printf("retake verification: checkpoint=%ld target=%ld replayed=%ld frames match\n",
                                start, played, played - start);
                }
                else
                    std::printf("movie verification: %ld frames match\n", played);
                if (retake)
                    succeeded = beginRetake(played, *boundary, retakeInput);
            }
            std::printf("drive %s pass=%u frames=%ld error=%ld\n", succeeded ? "complete" : "failed",
                        drivePass, played, jp::Read(report.playbackError));
            std::fflush(stdout);
            passed = passed && succeeded;
            completedDrives += succeeded;
            pending = None;
            MessageBeep(succeeded ? MB_OK : MB_ICONEXCLAMATION);
        } else if (driveReady) {
            const auto frames = static_cast<LONG>(driveTrace.size());
            const bool advanced = retailTest ? AdvancedUpdates(requested, boundary, frames) :
                AdvancedFrames(requested, boundary, frames, report.playbackExtraTimerTicks);
            PrintPlaybackTimer(report);
            PrintPlaybackAudio(report);
            const bool saved = SaveDriveLog(directory, report, *checkpoint, drivePass, restoreCheckpointRng);
            const bool retailObserved = !retailTest || SaveRetailTestLog(directory, report, drivePass);
            if (rngTraceFrame)
                PrintFrameRng(report.playbackRng, drivePass, "replay");
            if (rngTraceFrame || streaming.frame)
                SavePedStreamLog(directory, report, drivePass);
            if (streamingIoLimit)
                SaveStreamIoLog(directory, report, drivePass);
            bool succeeded = advanced && saved && retailObserved;
            if (report.previewWithoutFade && boundary) {
                const auto& fade = report.previewFadeSample;
                std::printf("fade preview endpoint sampled=%u retailFrame=%lu status=%lu alpha=%lu "
                            "direction=%lu fading=%u cutscene=%u splash=%u black=%u controlMask=%04x "
                            "movementReady=%u showedWorld=%u hidOverlay=%u renderRngDraws=%lu\n",
                            fade.sampled, fade.frame, fade.status, fade.alpha,
                            fade.direction, fade.fading, fade.cutscene, fade.splash, fade.black,
                            static_cast<unsigned>(fade.controlMask), fade.movementReady, fade.showedWorld,
                            fade.hidOverlay, fade.renderRngDraws);
                std::printf("fade preview render lists=%ld queueChanges=%ld skippedEntityPreparation=%ld\n",
                            jp::Read(report.previewFadeListBuilds), jp::Read(report.previewFadeQueueChanges),
                            jp::Read(report.previewFadePreRenderSkipped));
            }
            if (report.previewWithoutBlur) {
                const auto skipped = jp::Read(report.previewBlurSkipped);
                if (jp::Read(report.playbackError) == jp::previewBlurHookError)
                    Note("The JP motion-blur call did not match. The diagnostic preview could not run.");
                std::printf("preview blur bypass pass=%u renderCalls=%ld\n", drivePass, skipped);
                succeeded = succeeded && skipped > 0;
            }
            if (succeeded && draft) {
                if (draft->previewFrame) {
                    std::printf("draft preview at frame %u\n", draft->previewFrame);
                } else {
                    const bool verifying = draftCandidate.has_value();
                    succeeded = CaptureOrVerifyDraft(report, *movie, *movieSettings, draftCandidate);
                    if (succeeded && verifying && !publishedDraft) {
                        try {
                            if (FingerprintSlot(slotPath) != checkpoint->slot)
                                throw std::runtime_error("The staged checkpoint changed during draft verification.");
                            jp::WriteMovieFile(directory / L"movie.vctas", *draftCandidate);
                            publishedDraft = true;
                            std::puts("draft verified and saved file=movie.vctas");
                        } catch (const std::exception& failure) {
                            std::printf("draft export failed: %s\n", failure.what());
                            succeeded = false;
                        }
                    }
                }
            } else if (succeeded && movie) {
                const auto& expected = clockReference ? *clockReference : *movie;
                if (retake) {
                    const auto actual = CaptureDriveMovie(report, movie->settings, frames);
                    std::ostringstream comparison;
                    succeeded = tas::CompareFrames(comparison, std::span(expected.frames).first(frames), actual.frames, 1);
                    std::printf("movie verification: %s", comparison.str().c_str());
                } else {
                    succeeded = VerifyMovie(report, expected, clockReference ? "clock trace verification" : "movie verification");
                }
                if (succeeded && retake) {
                    timeline = Timeline{};
                    succeeded = AppendRetakePrefix(timeline, report, frames);
                    if (succeeded) {
                        succeeded = beginRetake(frames, *boundary, requested.input);
                    } else {
                        Note("The verified prefix is missing clock, audio, or RNG samples needed for a retake.");
                    }
                } else if (succeeded && clockPreviewFrame) {
                    std::printf("clock preview at frame %u. Use Insert to run or Page Down to step live.\n",
                                clockPreviewFrame);
                }
            } else if (succeeded && recordDrive) {
                if (driveMovie) {
                    succeeded = VerifyMovie(report, *driveMovie);
                } else if (std::all_of(report.playerAfter, report.playerAfter + frames,
                                       [](const auto& state) { return state.afterIdle.rngValid != 0; })) {
                    auto settings = *movieSettings;
                    settings.snapshot = checkpoint->slot;
                    driveMovie = CaptureDriveMovie(report, settings, driveTrace.size());
                    std::printf("movie captured pass=%u frames=%ld\n", drivePass, frames);
                } else {
                    Note("The driving pass has a missing RNG sample. No movie was captured.");
                    succeeded = false;
                }
            }
            std::printf("drive %s pass=%u frames=%ld error=%ld\n", succeeded ? "complete" : "failed",
                        drivePass, jp::Read(report.played), jp::Read(report.playbackError));
            std::fflush(stdout);
            passed = passed && succeeded;
            completedDrives += succeeded;
            pending = None;
            MessageBeep(succeeded ? MB_OK : MB_ICONEXCLAMATION);
        }
        if (pending == Rewind && (jp::Read(report.playbackError) ||
                                 (jp::Read(report.playbackDone) && boundary))) {
            const auto count = jp::Read(report.playbackCount);
            const bool batched = rewindStart || *rewindFrames > static_cast<LONG>(jp::captureLimit);
            PrintPlaybackTimer(report, rewindOffset);
            PrintPlaybackAudio(report, rewindOffset);
            const auto& source = *checkpoints[operationSlot - 1];
            const bool saved = SaveDriveLog(directory, report, source, rewindPass, restoreCheckpointRng, true,
                                            rewindOffset, batched ? *rewindFrames : 0, rewindStart);
            if (report.traceFirstRngMismatch) {
                if (report.foundRngMismatch)
                    PrintFrameRng(report.playbackRng, rewindPass, "rewind", true, static_cast<unsigned>(rewindOffset));
                else if (rewindOffset + count == *rewindFrames)
                    Note("Rewind captured no RNG mismatch.");
            } else if (report.playbackRng.frame) {
                PrintFrameRng(report.playbackRng, rewindPass, "rewind", false, static_cast<unsigned>(rewindOffset));
            }
            bool verified = saved && AdvancedFrames(requested, boundary, count, report.playbackExtraTimerTicks) &&
                            VerifyRewind(report, timeline, rewindOffset, count, rewindAlternate);
            if (verified) {
                if (batched)
                    std::printf("rewind batch verification frames=%ld-%ld: %ld frames match\n",
                                rewindOffset + 1, rewindOffset + count, count);
                rewindOffset += count;
                if (rewindOffset < *rewindFrames) {
                    if (startRewindBatch(*boundary))
                        continue;
                    verified = false;
                } else {
                    finishRewind(*boundary);
                }
            }
            if (!verified) {
                Note("Rewind verification failed. Restore the checkpoint with F8 and F9 to continue.");
                if (timelineOperation)
                    cancelTimelineOperation(ui::Text(L"Seek verification failed.", L"跳转校验失败。"));
                if (seeking && timelineWindow)
                    timelineWindow->Notice(ui::Text(L"Seek verification failed. Check the control log.", L"跳转校验失败。请查看控制日志。"));
                MessageBeep(MB_ICONEXCLAMATION);
                passed = false;
            }
            pending = None;
        }
        if (IsStep(pending) && boundary && !report.movieRetailEnabled && (movieReplayPreview || requested.retailPlaying ||
                                           boundary->retailPlaying || boundary->lastStep.retailReplay)) {
            const bool one = AdvancedUpdates(requested, boundary, 1);
            PrintBoundary(one ? "retail replay step" : "retail replay step unexpected", *boundary);
            if (recordManual && !movieReplayPreview)
                Note("Retail replay preview. Load the checkpoint to return to the movie.");
            movieReplayPreview = recordManual;
            movieNextCursor.reset();
            hudInput.reset();
            shotCadence = {};
            lastAmmoSpent = 0;
            steps += one;
            passed = passed && one;
            pending = None;
            requestRecordingStop("retail replay started", true);
        } else if (IsStep(pending) && boundary) {
            const auto& step = boundary->lastStep;
            const auto& timer = step.retailTimer;
            const bool one = !timer.clockTraceMismatch && step.retailTimerMatched &&
                step.missionAudio.mismatch == jp::MissionAudioMismatch::None && !step.engineAudio.mismatchCall &&
                AdvancedFrames(requested, boundary, 1, step.retail.Active() ? step.retail.timerDelta - 1 : timer.updates - 1);
            const bool replaying = pending == ReplayStep;
            const bool movieStep = recordManual && (review || movieNextCursor.has_value());
            movieNextCursor.reset();
            PrintBoundary(one ? (replaying ? "replay step ok" : "step ok") : "step unexpected", *boundary);
            if (step.worldInput.recorded) {
                std::printf("retail transition world input cursor=%ld mask=%02x digest=%016llx result=%s\n",
                            boundary->cursor, step.inputMismatch, static_cast<unsigned long long>(step.worldInput.digest),
                            step.verified ? "verified" : "differed");
            }
            if (timer.updates != 1 || !step.retailTimerMatched)
                std::printf("retail timer observed=%lu timer=%ld->%ld sequence=%s\n",
                            timer.updates, requested.timerFrame, boundary->timerFrame,
                            step.retailTimerMatched ? "matched" : "differed");
            if (timer.clockTraceMismatch)
                std::printf("recorded step clock mismatch call=%lu. Restore the checkpoint to continue.\n",
                            timer.clockTraceMismatch);
            if (recordManual || timer.updates != 1 || !step.retailTimerMatched)
                WriteRetailTimer(stdout, checkpoint ? requested.cursor - checkpoint->boundary.cursor + 1 : 0, timer);
            if (recordManual && checkpoint) {
                const auto movieFrame = requested.cursor - checkpoint->boundary.cursor + 1;
                if (step.budget.streaming)
                    std::printf("population budget movieFrame=%ld streaming=%u population=%u\n", movieFrame,
                        static_cast<unsigned>(step.budget.streaming), static_cast<unsigned>(step.budget.population));
                WriteWantedStep(stdout, movieFrame, step.wanted);
                WriteMissionAudioStep(stdout, movieFrame, step.missionAudio);
                WriteEngineAudioStep(stdout, movieFrame, step.engineAudio);
                WriteGameplayTrace(stdout, movieFrame, step.gameplayTrace);
            }
            if (one)
                PrintStepRng(*boundary, replaying);
            if (report.controlTraceRng) {
                PrintFrameRng(report.playbackRng, 0, replaying ? "step replay" : "recording", traceRngMismatch);
                report.controlTraceRng = false;
            }
            if (recordManual) {
                const auto& before = requested.player;
                const auto& after = boundary->player;
                const auto& frame = boundary->lastStep;
                const bool sampled = one && frame.verified;
                if (sampled && checkpoint)
                    showInput(boundary->cursor - checkpoint->boundary.cursor, frame);
                else
                    hudInput.reset();
                if (sampled && frame.keyboardEvents.count) {
                    std::printf("frame keyboard events cursor=%ld count=%u mode=%s\n", requested.cursor,
                                static_cast<unsigned>(frame.keyboardEvents.count), replaying ? "replay" : "live");
                    std::fflush(stdout);
                }
                lastAmmoSpent = sampled ? jp::AmmoSpent(before.weapon, after.weapon) : 0;
                shotCadence.Observe(static_cast<std::uint32_t>(boundary->cursor),
                                    sampled && frame.fireHeld && jp::CanEstimateShot(before, after), lastAmmoSpent);
                if (one)
                    PrintGameplayTelemetry(*boundary, lastAmmoSpent, shotCadence.Timing());
            }
            if (one && queuedMouse && !continuous && !replaying && boundary->lastStep.verified) {
                const auto& mouse = boundary->lastStep.input.mouseNew;
                std::printf("mouse step cursor=%ld x=%g y=%g\n", requested.cursor,
                            jp::MouseAxis(mouse, jp::mouseXOffset), jp::MouseAxis(mouse, jp::mouseYOffset));
                std::fflush(stdout);
            }
            passed = passed && one;
            steps += one;
            if (one && checkpoint && requested.cursor >= checkpoint->boundary.cursor) {
                const auto index = static_cast<std::size_t>(requested.cursor - checkpoint->boundary.cursor);
                const auto& frame = boundary->lastStep;
                if (!frame.verified || (movieStep && !frame.rngValid)) {
                    if (!frame.verified)
                        std::printf("world input rejected cursor=%ld sampled=%u inputMask=%02x\n",
                                    boundary->cursor, static_cast<unsigned>(frame.sampled), frame.inputMismatch);
                    Note(frame.verified ? "The movie step is missing its RNG sample. Restore the checkpoint to continue." :
                         "The world-update input check failed. This step cannot be reused.");
                    passed = false;
                } else if (replaying) {
                    const bool alternate = review ? review->alternate : boundaryTake.value_or(timeline.branching);
                    const auto& entry = *timeline.FrameAt(index, alternate);
                    const auto& expected = entry.sample;
                    const bool input = expected.SameInput(frame) && expected.worldInput == frame.worldInput &&
                        expected.retail == frame.retail;
                    const bool gameplay = expected.gameplay == frame.gameplay;
                    const bool haveRng = expected.rngValid && frame.rngValid;
                    const bool rng = expected.rngSeed == frame.rngSeed;
                    const bool budget = expected.budget.Matches(frame.budget);
                    std::printf("replay comparison cursor=%ld input=%s gameplay=%s rng=%s budget=%s\n",
                                requested.cursor, input ? "matched" : "differed",
                                gameplay ? "matched" : "differed",
                                haveRng ? (rng ? "matched" : "differed") : "unavailable",
                                budget ? "matched" : "differed");
                    if (const auto* diagnostics = timeline.Diagnostics(entry); !gameplay && diagnostics)
                        PrintGameplayDifference(static_cast<LONG>(index) + 1, *diagnostics, frame.gameplayTrace);
                    std::fflush(stdout);
                    replayed += input;
                    replayDifferences += !gameplay || (haveRng && !rng) || !budget;
                    passed = passed && input;
                    if (movieStep) {
                        if (input && gameplay && haveRng && rng && budget) {
                            movieNextCursor = boundary->cursor;
                            boundaryTake = alternate;
                        } else {
                            std::printf("replay mismatch movieFrame=%zu expectedGameplay=%016llx actualGameplay=%016llx "
                                "expectedRng=%08lx actualRng=%08lx\n", index + 1,
                                static_cast<unsigned long long>(expected.gameplay),
                                static_cast<unsigned long long>(frame.gameplay), expected.rngSeed, frame.rngSeed);
                            if (review) {
                                const auto* reason = !input ? ui::Text(L"input mismatch", L"输入不一致") :
                                    !gameplay ? ui::Text(L"gameplay mismatch", L"游戏状态不一致") :
                                    !rng || !haveRng ? ui::Text(L"RNG mismatch", L"随机数状态不一致") :
                                    ui::Text(L"Population budget mismatch", L"人口更新预算不一致");
                                review->failure = ui::Text(L"Frame ", L"第 ") + std::to_wstring(index + 1) +
                                    ui::Text(L" · ", L" 帧 · ") + reason;
                            }
                            Note("The recorded prefix desynced. Restore the checkpoint to continue.");
                            passed = false;
                        }
                    }
                } else {
                    const auto* expected = timeline.FrameAt(index);
                    const auto& audio = frame.missionAudio;
                    bool timedDialogueChanged = false;
                    if (expected && expected->sample.audioCaptured && audio.Complete()) {
                        const auto& replies = expected->sample.audioReplies;
                        // A retake can change a confirmed dialogue finish with the same controller input.
                        const auto count = (std::min)(static_cast<std::size_t>(audio.count), replies.size());
                        for (std::size_t i = 0; i < count; ++i) {
                            const auto& event = audio.events[i];
                            const auto& prior = replies[i];
                            if (event.action == jp::MissionAudioAction::Finished && event.clock.finishAfter &&
                                prior.action == event.action && prior.slot == event.slot && prior.result != event.result) {
                                timedDialogueChanged = true;
                                break;
                            }
                        }
                    }
                    const bool matchesPrefix = !movieStep || !expected || !expected->sample.SameInput(frame) ||
                        timedDialogueChanged ||
                        (expected->sample.worldInput == frame.worldInput && expected->sample.retail == frame.retail &&
                         expected->sample.gameplay == frame.gameplay && expected->sample.rngValid &&
                         expected->sample.rngSeed == frame.rngSeed);
                    if (matchesPrefix) {
                        if (timeline.Record(index, requested.cursor, frame, boundary->player.weapon,
                                            shotCadence, lastAmmoSpent, timedDialogueChanged))
                            expireCheckpointsAfter(requested.cursor);
                        if (movieStep) {
                            movieNextCursor = boundary->cursor;
                            boundaryTake = timeline.branching;
                        }
                    } else {
                        Note("The recorded prefix desynced. Restore the checkpoint to continue.");
                        passed = false;
                    }
                }
            }
            if (review && movieNextCursor != boundary->cursor)
                review->stop = true;
            if (continuous) {
                if (movieNextCursor == boundary->cursor) {
                    continuous->lastFrame = boundary->cursor - checkpoint->boundary.cursor;
                    continuous->timerFrame = boundary->timerFrame;
                    continuous->milliseconds = boundary->milliseconds;
                    continuous->clockRemainder = boundary->clockRemainder;
                } else {
                    requestRecordingStop("update verification failed", true);
                }
            }
            pending = None;
        }
        if ((pending == Save || pending == Load) && providerKey.Ready(GetTickCount64())) {
            const auto result = CheckProviderResult(log, providerOffset, pending, operationSlot);
            if (result == ProviderResult::GraphicsFailed) {
                FinishRngInterval(report, "load graphics failure", traceBegin, requested, nullptr, nullptr);
                InterlockedExchange(&report.command, jp::Freeze);
                InterlockedExchange(&report.controlForceSample, 0);
                pending = None;
                rewindFrames.reset();
                seeking = false;
                passed = false;
                Note("Checkpoint rejected: the provider could not recreate graphics objects.");
                cancelTimelineOperation(ui::Text(L"Graphics restore failed. Restart Vice City before retrying.",
                                                 L"画面资源恢复失败。请重启游戏后重试。"));
            } else if (result == ProviderResult::Complete) {
                // The provider runs outside gated idle. Sample its restored boundary.
                InterlockedExchange(&report.controlForceSample, 1);
                pending = pending == Save ? FinishSave : FinishLoad;
            }
        }
        if (pending == FinishSave && !jp::Read(report.controlForceSample)) {
            if (const auto saved = Parked(report)) {
                const bool rngQuiet = FinishRngInterval(report, "save", traceBegin, requested, &*saved, nullptr);
                PrintStreamCursorInterval("save", requested, *saved);
                allowCheckpointFileIO();
                const auto slot = FingerprintSlot(CheckpointPath(directory, operationSlot));
                auto& savedCheckpoint = checkpoints[operationSlot - 1];
                if (operationSlot != 1)
                    savedCheckpoint.reset();
                if (slot && SameTime(*saved, requested) && saved->worldCalls == requested.worldCalls &&
                    saved->cursor == requested.cursor) {
                    Checkpoint captured{requested, *slot, {}, {}};
                    captured.boundary.cdLastSectorValid = requested.cdLastSectorValid &&
                        saved->cdLastSectorValid && requested.cdLastSector == saved->cdLastSector;
                    if (rngQuiet && requested.rngValid && saved->rngValid && requested.rngSeed == saved->rngSeed)
                        captured.rngSeed = saved->rngSeed;
                    if (operationSlot != 1) {
                        pending = None;
                        if (!captured.rngSeed || !captured.boundary.cdLastSectorValid || saved->input != requested.input ||
                            !saved->gameplayDigestValid || !requested.gameplayDigestValid ||
                            saved->gameplayDigest != requested.gameplayDigest || saved->dialogue != requested.dialogue) {
                            Note("Drive checkpoint rejected. The boundary changed during the save.");
                            if (timelineOperation)
                                cancelTimelineOperation(ui::Text(L"Checkpoint could not be verified.", L"无法校验检查点。"));
                            MessageBeep(MB_ICONEXCLAMATION);
                            continue;
                        }
                        savedCheckpoint = captured;
                        checkpointAlternate[operationSlot - 1] = timeline.branching;
                        std::printf("drive checkpoint saved slot=%u movieFrame=%ld gameplay=%016llx\n",
                                    operationSlot, saved->cursor - checkpoint->boundary.cursor,
                                    static_cast<unsigned long long>(saved->gameplayDigest));
                        PrintCheckpointRng(*savedCheckpoint);
                        ++saves;
                        const auto frame = saved->cursor - checkpoint->boundary.cursor;
                        timeline.Checkpoints().insert(frame);
                        allowCheckpointFileIO();
                        const bool archived = ArchiveTimelineCheckpoint(directory, operationSlot, captured);
                        if (archived)
                            timeline.Snapshots()[frame] = captured.slot;
                        else
                            Note("Could not archive the checkpoint snapshot. The live slot remains available.");
                        if (timelineOperation && timelineSaveSlot == operationSlot)
                            cancelTimelineOperation(archived ? ui::Text(L"Checkpoint saved to disk.", L"检查点已保存到磁盘。") :
                                ui::Text(L"Checkpoint available in this session only.", L"检查点仅在本次会话可用。"));
                        std::printf("checkpoint archive movieFrame=%ld saved=%u\n", frame, static_cast<unsigned>(archived));
                        std::fflush(stdout);
                        MessageBeep(MB_OK);
                        continue;
                    }
                    checkpoint = captured;
                    std::fill(checkpoints.begin() + 1, checkpoints.end(), std::nullopt);
                    timeline = {};
                    if (timelineWindow)
                        timelineWindow->FollowCurrent();
                    driveMovie.reset();
                    movieReplayPreview = false;
                    restoredCheckpoint = false;
                    PrintBoundary("checkpoint saved", checkpoint->boundary);
                    std::fputs("gameplay lighting at checkpoint save", stdout);
                    WriteSceneLighting(stdout, checkpoint->boundary.lighting);
                    std::putchar('\n');
                    PrintCheckpointRng(*checkpoint);
                    if (checkpoint->rngSeed) {
                        if (!WriteCheckpoint(exportPath, *checkpoint))
                            Note("Could not write checkpoint.v1 for cross-process replay.");
                        else if (recordManual) {
                            movieNextCursor = saved->cursor;
                            boundaryTake = false;
                            InterlockedExchange(&report.controlRecordKeys, 1);
                        }
                    }
                    ++saves;
                    if (timelineOperation && operationSlot == 1 &&
                        timelineOperation->action == TimelineAction::Checkpoint)
                        cancelTimelineOperation(ui::Text(L"Start checkpoint saved.", L"已保存起点检查点。"));
                    MessageBeep(MB_OK);
                } else {
                    Note(slot ? "Save completed outside the requested boundary. Checkpoint rejected." :
                         "Could not read the slot after saving. Checkpoint rejected.");
                    passed = false;
                    if (timelineOperation)
                        cancelTimelineOperation(ui::Text(L"Checkpoint save failed.", L"保存检查点失败。"));
                }
                pending = None;
            }
        }
        if (pending == FinishLoad && !jp::Read(report.controlForceSample)) {
            const auto& load = checkpoints[operationSlot - 1];
            if (const auto restored = Parked(report); restored && load) {
                const auto& saved = load->boundary;
                const bool checkGameplayDigest = saved.gameplayDigestValid &&
                    (operationSlot != 1 || load->importedInput.has_value());
                const bool rngQuiet = FinishRngInterval(report, "load", traceBegin, requested, &*restored, &saved);
                PrintStreamCursorInterval("load", requested, *restored, &saved);
                const auto restoredSlotPath = CheckpointPath(directory, operationSlot);
                allowCheckpointFileIO();
                if (FingerprintSlot(restoredSlotPath) != load->slot) {
                    Note("The selected slot changed or could not be read during load. Checkpoint rejected.");
                    passed = false;
                    pending = None;
                } else if (!SameTime(*restored, saved) || restored->worldCalls != requested.worldCalls) {
                    PrintBoundary("restore timing differed", *restored);
                    passed = false;
                    pending = None;
                } else if (checkGameplayDigest &&
                           (!restored->gameplayDigestValid || restored->gameplayDigest != saved.gameplayDigest)) {
                    std::printf("drive checkpoint gameplay differs expected=%016llx actual=%016llx valid=%u\n",
                                static_cast<unsigned long long>(saved.gameplayDigest),
                                static_cast<unsigned long long>(restored->gameplayDigest),
                                restored->gameplayDigestValid);
                    std::fflush(stdout);
                    MessageBeep(MB_ICONEXCLAMATION);
                    passed = false;
                    pending = None;
                } else {
                    restoreInputsMatched = load->importedInput ?
                        FingerprintInput(restored->input) == *load->importedInput : restored->input == saved.input;
                    if (restoreCheckpointRng && (!rngQuiet || !load->rngSeed || !requested.rngValid ||
                        !restored->rngValid || !restoreInputsMatched ||
                        (restored->rngSeed != requested.rngSeed && restored->rngSeed != *load->rngSeed))) {
                        Note("Checkpoint RNG rejected. The frozen load did not preserve verified input or RNG state.");
                        passed = false;
                        pending = None;
                    } else {
                        report.controlRestore = {saved.cursor, saved.timerFrame, saved.milliseconds,
                            restored->worldCalls, saved.clockRemainder, restored->rngSeed,
                            load->rngSeed.value_or(0), restored->cdLastSector, saved.cdLastSector,
                            restoreCheckpointRng, restoreCheckpointRng && saved.cdLastSectorValid,
                            load->importedInput ? restored->input : saved.input,
                            saved.dialogue, saved.gameplayDigest, checkGameplayDigest, false, {}, {}, {}, {}, {}, 0, {}, 0, 0, {}, {}};
                        // Diagnostic A/B switch: with no-restore.v1 staged the
                        // controller applies no table/arena repairs at all, so a
                        // symptom that persists cannot be blamed on the restore.
                        const bool restoresDisabled = std::filesystem::is_regular_file(noRestorePath);
                        if (restoresDisabled) {
                            std::printf("checkpoint restores disabled (no-restore.v1)\n");
                            std::fflush(stdout);
                        } else {
                        const bool donorRepairsDisabled = std::filesystem::is_regular_file(noDonorPath);
                        if (donorRepairsDisabled) {
                            std::printf("start-snapshot donor repairs disabled (no-donor.v1)\n");
                            std::fflush(stdout);
                        }
                        report.controlRestore.restorePathConnections =
                            ReadCheckpointTables(restoredSlotPath,
                                                 donorRepairsDisabled ? std::filesystem::path{} :
                                                     CheckpointPath(directory, 1),
                                                 report.controlRestore, report.floatRestore);
                        // The address-keyed float pass is unsafe by default: with
                        // ForceRecreate the provider re-creates objects at new
                        // addresses, so snapshot addresses no longer hold the same
                        // logical data and a blind write corrupts live state. It
                        // stays behind an explicit marker for experiments.
                        if (!std::filesystem::is_regular_file(floatRestorePath))
                            report.floatRestore.count = 0;
                        }
                        InterlockedExchange(&report.controlRestoreAccepted, 0);
                        InterlockedExchange(&report.checkpointDirectoryResult, 0);
                        InterlockedExchange(&report.controlRestorePending, jp::RestoreQueued);
                        pending = AwaitCursor;
                    }
                }
            }
        }
        if (pending == AwaitCursor && !jp::Read(report.controlRestorePending)) {
            const auto& load = checkpoints[operationSlot - 1];
            if (const auto restored = Parked(report); restored && load) {
                const auto& saved = load->boundary;
                pending = None;
                const auto pathResult = jp::Read(report.checkpointDirectoryResult);
                if (pathResult == 1)
                    Note("Restored checkpoint now uses the local game directory.");
                else if (pathResult < 0)
                    Note("Could not rebase the checkpoint game directory. Replay was not started.");
                if (jp::Read(report.controlRestoreAccepted) && restored->cursor == saved.cursor && SameTime(*restored, saved)) {
                    const bool rngMatched = load->rngSeed && restored->rngValid && restored->rngSeed == *load->rngSeed;
                    const bool diskRestoreRequested = report.controlRestore.restoreCdLastSector;
                    const bool diskMatched = restored->cdLastSectorValid &&
                                             restored->cdLastSector == saved.cdLastSector;
                    const bool verified = restoreInputsMatched && (!restoreCheckpointRng || rngMatched) &&
                                          (!diskRestoreRequested || diskMatched);
                    PrintBoundary(restoreInputsMatched ? "checkpoint restored, input matched" :
                                  "checkpoint restored, input differed", *restored);
                    if (load->rngSeed && restored->rngValid) {
                        std::printf("rng checkpoint comparison mode=%s saved=%08lx loaded=%08lx result=%s\n",
                                    restoreCheckpointRng ? "restore" : "observe", *load->rngSeed,
                                    restored->rngSeed, rngMatched ? "matched" : "differed");
                        std::fflush(stdout);
                    } else {
                        Note("rng checkpoint comparison unavailable");
                    }
                    if (diskRestoreRequested) {
                        std::printf("streaming cursor checkpoint mode=restore saved=%08lx loaded=%08lx result=%s\n",
                                    saved.cdLastSector, restored->cdLastSector, diskMatched ? "matched" : "differed");
                        std::fflush(stdout);
                    }
                    if (report.controlRestore.restorePathConnections) {
                        std::printf("checkpoint path connections restored changed=%u entries=%zu\n",
                                    report.checkpointPathLinksRestored, report.controlRestore.pathConnections.size());
                        std::printf("checkpoint streaming states restored changed=%u entries=%zu\n",
                                    report.checkpointStreamingStatesRestored, report.controlRestore.streamingInfoStates.size());
                        std::printf("checkpoint path node indices restored changed=%u entries=%zu\n",
                                    report.checkpointPathNodeIndicesRestored, report.controlRestore.pathNodeFirstLinks.size());
                        if (report.controlRestore.sectorNodes.pool)
                            std::printf("checkpoint sector pool flags restored changed=%u entries=%d\n",
                                        report.checkpointSectorFlagsRestored,
                                        jp::sectorNodePoolSize + jp::sectorEntryPoolSize);
                        if (report.controlRestore.assetWordCount)
                            std::printf("checkpoint asset data restored changed=%u candidates=%u skipped=%u\n",
                                        report.checkpointAssetWordsRestored, report.controlRestore.assetWordCount,
                                        report.checkpointAssetWordsSkipped);
                        std::printf("checkpoint transmission data restored changed=%u entries=%zu\n",
                                    report.checkpointTransmissionWordsRestored,
                                    report.controlRestore.transmissionWords.size() * jp::transmissionStaticWordCount);
                        if (report.controlRestore.entityWordCount)
                            std::printf("checkpoint entity words restored changed=%u candidates=%u\n",
                                        report.checkpointEntityWordsRestored,
                                        report.controlRestore.entityWordCount);
                        if (report.floatRestore.count)
                            std::printf("checkpoint float words restored changed=%u candidates=%u\n",
                                        report.checkpointFloatWordsRestored, report.floatRestore.count);
                        std::printf("pool dump count=%ld\n", static_cast<long>(jp::Read(report.poolDumpCount)));
                        for (unsigned i = 0; i < static_cast<unsigned>(jp::Read(report.poolDumpCount)) &&
                                             i < jp::poolDumpLimit; ++i) {
                            const auto& pool = report.poolDump[i];
                            std::printf("pool global=0x%08X pool=0x%08X entries=0x%08X flags=0x%08X size=%lu\n",
                                        pool.global, pool.pool, pool.entries, pool.flags,
                                        static_cast<unsigned long>(pool.size));
                        }
                        std::printf("checkpoint live scan:");
                        for (unsigned i = 0; i < jp::checkpointLiveScanCount; ++i)
                            std::printf(" %08X", report.checkpointLiveScan[i]);
                        std::printf("\n");
                        std::printf("skin scan models=%u anomalous=%u\n",
                                    report.skinScanModels, report.skinDumpCount);
                        for (unsigned i = 0; i < report.skinDumpCount; ++i) {
                            const auto& skin = report.skinDump[i];
                            std::printf("skin dump geometry=0x%08X anomaly=%u:", skin.geometry, skin.anomaly);
                            for (unsigned w = 0; w < skin.anomaly && w < std::size(skin.anomalyIndex); ++w)
                                std::printf(" [%u]=%08X", skin.anomalyIndex[w], skin.anomalyValue[w]);
                            std::printf("\n");
                            std::printf("skin mtl geometry=0x%08X inline64:", skin.geometry);
                            for (unsigned w = 0; w < 8; ++w)
                                std::printf("%s%08X", w ? "," : "", skin.inline64[w]);
                            std::printf(" mat0:");
                            for (unsigned w = 0; w < 8; ++w)
                                std::printf("%s%08X", w ? "," : "", skin.mat0[w]);
                            std::printf(" tex0:");
                            for (unsigned w = 0; w < 8; ++w)
                                std::printf("%s%08X", w ? "," : "", skin.tex0[w]);
                            std::printf("\n");
                        }
                        std::fflush(stdout);
                    }
                    ++loads;
                    reportedPark = true;
                    passed = passed && verified;
                    if (verified && batchFrames && retake) {
                        if (timelineOperation)
                            cancelTimelineOperation({});
                        ++drivePass;
                        batchOffset = saved.cursor - checkpoint->boundary.cursor;
                        timeline = Timeline{};
                        retakeInput = operationSlot == 1 ? restored->input : jp::InputStates{};
                        const auto target = static_cast<LONG>(clockPreviewFrame);
                        std::printf("retake restore origin slot=%u movieFrame=%ld target=%ld replayFrames=%ld\n",
                                    operationSlot, batchOffset, target, target - batchOffset);
                        std::fflush(stdout);
                        if (batchOffset) {
                            try {
                                AppendRetakeRemainder(timeline, *movie, static_cast<std::size_t>(batchOffset));
                            } catch (const std::exception& failure) {
                                std::printf("Retake could not open the archived prefix: %s\n", failure.what());
                                passed = false;
                                if (timelineOperation)
                                    cancelTimelineOperation(ui::Text(L"Could not open the archived prefix.", L"无法打开已存档的前缀。"));
                                continue;
                            }
                        }
                        if (batchOffset == target) {
                            if (!controlTrace.empty()) {
                                controlTraceStart = target;
                                controlTraceOffset = 0;
                                replayingControlTrace = true;
                                restoredCheckpoint = false;
                                pending = Drive;
                                const auto count = (std::min)(controlTrace.size(), static_cast<std::size_t>(jp::captureLimit));
                                PreparePlayback(report, std::span(controlTrace).first(count), -1);
                                std::printf("control trace replay start movieFrame=%ld frames=%zu\n",
                                            target, controlTrace.size());
                                std::fflush(stdout);
                                armPlayback(*restored, static_cast<DWORD>(count));
                            } else {
                                passed = beginRetake(target, *restored, retakeInput) && passed;
                            }
                        } else {
                            restoredCheckpoint = false;
                            pending = Drive;
                            startMovieBatch(*restored);
                        }
                        continue;
                    }
                    if (rewindFrames) {
                        rewindStart = saved.cursor - checkpoint->boundary.cursor;
                        std::printf("%s origin slot=%u movieFrame=%ld target=%ld\n",
                                    seeking ? "seek" : "rewind", operationSlot, rewindStart, *rewindFrames);
                        if (!verified) {
                            MessageBeep(MB_ICONEXCLAMATION);
                            if (timelineOperation)
                                cancelTimelineOperation(ui::Text(L"Checkpoint verification failed.", L"检查点校验失败。"));
                        } else if (*rewindFrames == rewindStart) {
                            finishRewind(*restored);
                        } else {
                            rewindOffset = rewindStart;
                            ++rewindPass;
                            if (startRewindBatch(*restored)) {
                                pending = Rewind;
                                continue;
                            }
                            Note("Rewind could not read the recorded prefix. Restore the checkpoint with F8 and F9.");
                            if (timelineOperation)
                                cancelTimelineOperation(ui::Text(L"Could not read the recorded inputs.", L"无法读取已录制的输入。"));
                            MessageBeep(MB_ICONEXCLAMATION);
                            passed = false;
                        }
                        rewindFrames.reset();
                        continue;
                    }
                    if (operationSlot != 1) {
                        if (verified) {
                            std::printf("checkpoint seek slot=%u movieFrame=%ld replayedFrames=0 gameplay=matched\n",
                                        operationSlot, restored->cursor - checkpoint->boundary.cursor);
                            positionTimeline(*restored, "checkpoint seek complete", checkpointAlternate[operationSlot - 1]);
                        } else {
                            MessageBeep(MB_ICONEXCLAMATION);
                        }
                        continue;
                    }
                    if (timeline.branching)
                        expireCheckpointsAfter(checkpoint->boundary.cursor + static_cast<LONG>(*timeline.branchStart));
                    timeline.branching = false;
                    restoredCheckpoint = verified;
                    if (recordManual && !movie && verified) {
                        movieReplayPreview = false;
                        movieNextCursor = restored->cursor;
                        boundaryTake = false;
                        InterlockedExchange(&report.controlRecordKeys, 1);
                    }
                    if (verified && batchFrames) {
                        ++drivePass;
                        batchOffset = 0;
                        restoredCheckpoint = false;
                        pending = Drive;
                        startMovieBatch(*restored);
                        continue;
                    }
                    if (verified && !driveTrace.empty()) {
                        if (retailTest && (restored->retailPlaying ||
                            !SetRetailTestClip(report, RetailTestClip(directory, drivePass + 1)))) {
                            Note(restored->retailPlaying ? "Use a live gameplay checkpoint for the retail replay test." :
                                 "Could not encode the test clip path for the retail executable.");
                            passed = false;
                            continue;
                        }
                        const auto tracedRngFrame = rngTraceFrame <= driveTrace.size() ? rngTraceFrame : 0;
                        PreparePlayback(report, driveTrace, -1, tracedRngFrame, streaming, streamingIoLimit, retailTest);
                        if (!movie) {
                            // Anchor the authored transitions to the loaded slot. Movies already carry old and new input.
                            auto& first = report.inputs[0].input;
                            first.keyboardOld = restored->input.keyboardNew;
                            first.mouseOld = restored->input.mouseNew;
                            first.controllerOld = restored->input.controllerNew;
                        }
                        restoredCheckpoint = false;
                        pending = Drive;
                        std::printf("drive started pass=%u cursor=%ld\n", ++drivePass, restored->cursor);
                        armPlayback(*restored, static_cast<DWORD>(driveTrace.size()));
                    } else {
                        MessageBeep(verified ? MB_OK : MB_ICONEXCLAMATION);
                    }
                } else {
                    PrintBoundary("game thread rejected the checkpoint boundary", *restored);
                    if (timelineOperation)
                        cancelTimelineOperation(ui::Text(L"Checkpoint verification failed.", L"检查点校验失败。"));
                    passed = false;
                }
            }
        }
        if (pending == None) {
            rewindFrames.reset();
            seeking = false;
        }
        std::optional<TimelineRequest> clickedAction;
        if (timelineWindow) {
            timelineWindow->Pump();
            clickedAction = timelineWindow->TakeRequest();
        }
        if (clickedAction && clickedAction->action == TimelineAction::Stop) {
            requestRecordingStop("timeline stop", false);
            if (review)
                review->stop = true;
            clickedAction.reset();
        }
        if (clickedAction && clickedAction->action == TimelineAction::Export) {
            if (!continuous && !review && !timelineOperation && pending == None && movieSettings && !movie &&
                !timeline.original.empty()) {
                exportTake = clickedAction->alternate;
                quit = true;
                break;
            }
            clickedAction.reset();
        }
        if (clickedAction && !timelineOperation && !continuous && !review && pending == None &&
            boundary && !movie && focused) {
            timelineOperation = clickedAction;
            timelineSaveSlot.reset();
            if (clickedAction->action == TimelineAction::Checkpoint ||
                (!checkpoint && clickedAction->action == TimelineAction::Record)) {
                if (!checkpoint) {
                    timelineSaveSlot = 1;
                } else {
                    const auto frames = checkpointFrames();
                    const auto matching = checkpointFrames(clickedAction->alternate);
                    const auto existing = std::find(matching.begin() + 1, matching.end(), clickedAction->frame);
                    if (timeline.Snapshots(clickedAction->alternate).contains(clickedAction->frame) ||
                        (existing != matching.end() && FingerprintSlot(CheckpointPath(directory,
                            static_cast<unsigned>(existing - matching.begin() + 1))) == checkpoints[existing - matching.begin()]->slot)) {
                        cancelTimelineOperation(ui::Text(L"This frame already has a cached checkpoint.", L"该帧已有缓存检查点。"));
                    } else {
                        if (diskCheckpointLoads) {
                            timelineSaveSlot = diskSaveSlot;
                        } else {
                            for (unsigned slot = diskSaveSlot; slot <= checkpointSlotCount; ++slot) {
                                if (!frames[slot - 1]) {
                                    timelineSaveSlot = slot;
                                    break;
                                }
                            }
                            if (!timelineSaveSlot) {
                                const auto oldest = std::min_element(frames.begin() + diskSaveSlot - 1, frames.end());
                                timelineSaveSlot = static_cast<unsigned>(oldest - frames.begin()) + 1;
                            }
                        }
                    }
                }
            }
        }

        if (startRetakeFromSnapshot && pending == None && boundary && !boundary->retailPlaying && focused) {
            startRetakeFromSnapshot = false;
            timelineOperation = TimelineRequest{TimelineAction::Seek, static_cast<LONG>(clockPreviewFrame), {}};
        }

        std::optional<TimelineRequest> automated;
        if (timelineOperation && pending == None && boundary && focused) {
            const auto now = GetTickCount64();
            ReadProviderSlot(log, slotLogOffset, selectedSlot);
            if (expectedSlot && selectedSlot == *expectedSlot) {
                expectedSlot.reset();
                slotRetryCount = 0;
            }
            if (expectedSlot && now >= slotDeadline) {
                if (slotRetryCount < 3) {
                    ++slotRetryCount;
                    expectedSlot.reset();
                    std::printf("checkpoint slot switch retry %u\n", slotRetryCount);
                    std::fflush(stdout);
                } else {
                    slotRetryCount = 0;
                    cancelTimelineOperation(ui::Text(L"Could not select the checkpoint. Check the provider keys.", L"无法选择检查点，请检查即时存档工具键位。"));
                }
            }
            if (timelineOperation && !expectedSlot && providerKey.Ready(now)) {
                const auto op = *timelineOperation;
                const bool atTarget = boundaryMatchesTake(*boundary, op.alternate) &&
                    boundary->cursor - checkpoint->boundary.cursor == op.frame;
                if (timelineLoadRequested && !atTarget) {
                    cancelTimelineOperation(ui::Text(L"Could not verify the selected frame. Check the control log.",
                        L"无法校验所选帧，请查看控制日志。"));
                } else if (atTarget && op.action == TimelineAction::Record && (GetAsyncKeyState(VK_LBUTTON) & 0x8000)) {
                    // Do not record the click that starts recording.
                } else if (atTarget && op.action == TimelineAction::Record) {
                    if (op.frame < static_cast<LONG>(jp::authoringFrameLimit)) {
                        timeline.branching = op.alternate;
                        beginRecording(*boundary);
                        cancelTimelineOperation({});
                    } else {
                        cancelTimelineOperation(ui::Text(L"The movie frame limit has been reached.", L"已达到录像帧数上限。"));
                    }
                } else if (atTarget && op.action == TimelineAction::Review) {
                    const auto end = static_cast<LONG>(timeline.FrameCount(op.alternate));
                    if (timelineWindow)
                        timelineWindow->FollowCurrent();
                    review = TimelineReview{op.alternate, op.frame, end, RecordingClock::now()};
                    InterlockedIncrement(&report.controlContinuousEpoch);
                    std::printf("timeline review started take=%s from=%ld frames=%ld targetFps=30\n",
                                op.alternate ? "alternate" : "original", review->start, review->end);
                    std::fflush(stdout);
                    cancelTimelineOperation({});
                } else if (atTarget && op.action == TimelineAction::Seek) {
                    cancelTimelineOperation(ui::Text(L"At selected frame.", L"已到所选帧。"));
                } else {
                    const bool saving = timelineSaveSlot && (*timelineSaveSlot == 1 || atTarget);
                    const auto slot = saving ? *timelineSaveSlot : selectTimelineSlot(op.frame, op.slot.value_or(selectedSlot), op.alternate);
                    if (selectedSlot != slot) {
                        const auto distance = (slot + checkpointSlotCount - selectedSlot) % checkpointSlotCount;
                        const bool next = distance <= checkpointSlotCount / 2;
                        const auto key = static_cast<WORD>(next ? VK_F7 : VK_F6);
                        if (providerKey.Start(key, window, now)) {
                            expectedSlot = 1 + (selectedSlot + (next ? 0 : checkpointSlotCount - 2)) % checkpointSlotCount;
                            slotDeadline = now + 3000;
                        } else if (slotRetryCount < 6) {
                            ++slotRetryCount;
                            std::printf("checkpoint slot switch key not sent (retry %u)\n", slotRetryCount);
                            std::fflush(stdout);
                        } else {
                            slotRetryCount = 0;
                            cancelTimelineOperation(ui::Text(L"Could not send the checkpoint key.", L"无法发送检查点按键。"));
                        }
                    } else {
                        automated = TimelineRequest{saving ? TimelineAction::Checkpoint : TimelineAction::Seek, op.frame, slot, op.alternate};
                    }
                }
            }
        }
        MSG message{};
        bool automaticCommand = false;
        while (automated || PeekMessageW(&message, reinterpret_cast<HWND>(-1), WM_HOTKEY, WM_HOTKEY, PM_REMOVE)) {
            const auto windowAction = std::exchange(automated, std::nullopt);
            automaticCommand |= windowAction.has_value();
            if (GetForegroundWindow() != window)
                continue;
            const auto key = windowAction ? static_cast<WPARAM>(
                windowAction->action == TimelineAction::Checkpoint ? 3 : seekKey) : message.wParam;
            const bool modifiedStep = key > modifiedStepBase && key <= modifiedStepBase + allStepModifiers;
            const bool coarseMouse = key > coarseMouseKeyBase && key < coarseMouseKeyBase + std::size(mouseKeys);
            const auto rawAction = modifiedStep ? 2 : coarseMouse ? key - coarseMouseKeyBase + mouseKeyBase : key;
            const auto action = rawAction == continuousShiftKey ? static_cast<WPARAM>(continuousKey) : rawAction;
            if (action == timelineKey) {
                showDesktopTools = !showDesktopTools;
                continue;
            }
            if (action == cursorLockKey) {
                lockStepCursor = !lockStepCursor;
                if (!lockStepCursor && !confineCursor)
                    cursorConfinement.Update(window, false);
                Note(lockStepCursor ? "Frame-step cursor lock enabled." : "Frame-step cursor lock disabled.");
                continue;
            }
            if (review) {
                if (action == continuousKey || action == 1)
                    review->stop = true;
                continue;
            }
            if (timelineOperation && !windowAction)
                continue;
            if (action == 2 && waitForPageDownRelease)
                continue;
            if (continuous) {
                if (action == continuousKey || action == 1)
                    requestRecordingStop("freeze requested", false);
                else if (action == 2 && !continuous->stopReason) {
                    continuous->stepAfterStop = !continuousStepPending && pending == None;
                    waitForPageDownRelease = true;
                    requestRecordingStop("Page Down single step", false);
                    std::printf("continuous single step requested movieFrame=%ld inFlight=%u\n",
                                continuousFrameBeforePoll.value_or(continuous->lastFrame),
                                static_cast<unsigned>(continuousStepPending));
                    std::fflush(stdout);
                } else if (action == 5)
                    Note("Press Home or Insert to freeze continuous recording before exporting.");
                continue;
            }
            if (action == 5) {
                if (pending != None) {
                    if (recordManual) {
                        Note("Wait for the pending operation to finish, then press F10 again to export.");
                        continue;
                    }
                    Note("Control ended with an operation pending.");
                    passed = false;
                }
                quit = true;
                break;
            }
            if (pending != None || jp::Read(report.controlRestorePending)) {
                if (!(repeatStep && key == 2 && pending == Step))
                    Note("An operation is pending. Wait for its log result.");
                continue;
            }
            if (action == continuousKey) {
                if (!boundary || !checkpoint || movie || movieReplayPreview ||
                    movieNextCursor != boundary->cursor) {
                    Note("Freeze at an active movie frame to start continuous recording.");
                    continue;
                }
                const auto frame = boundary->cursor - checkpoint->boundary.cursor;
                if (frame < 0 || frame >= static_cast<LONG>(jp::authoringFrameLimit)) {
                    Note("Seek to a movie frame below the recording limit before using Home.");
                    continue;
                }
                timeline.branching = boundaryTake.value_or(timeline.branching);
                beginRecording(*boundary);
            } else if (action == 1) {
                const bool freeze = jp::Read(report.command) != jp::Freeze;
                InterlockedExchange(&report.command, freeze ? jp::Freeze : jp::Run);
                Note(freeze ? "freeze requested" : "running");
                if (!freeze) {
                    restoredCheckpoint = false;
                    if (movieNextCursor)
                        Note("Movie paused. Restore the checkpoint with F8 and F9 before recording again.");
                    movieNextCursor.reset();
                    mouseX = mouseY = 0;
                    lastAmmoSpent = 0;
                    shotCadence = {};
                    hudInput.reset();
                }
                reportedPark = false;
            } else if (action == mouseModeKey) {
                if (queuedMouse) {
                    UnregisterMouseKeys();
                    queuedMouse = false;
                } else {
                    queuedMouse = RegisterMouseKeys();
                    if (!queuedMouse) {
                        Note("The numpad shortcuts are unavailable. Live mouse mode is still active.");
                        MessageBeep(MB_ICONEXCLAMATION);
                        continue;
                    }
                }
                mouseX = mouseY = 0;
                Note(queuedMouse ? "Mouse mode: queued." : "Mouse mode: live.");
            } else if (!boundary) {
                Note("Freeze in active gameplay and wait for a boundary before using this key.");
            } else if (queuedMouse && action >= mouseKeyBase && action < mouseKeyBase + std::size(mouseKeys)) {
                const auto& delta = mouseKeys[action - mouseKeyBase];
                if (action == mouseKeyBase) {
                    mouseX = mouseY = 0;
                } else {
                    const int units = coarseMouse ? 16 : 1;
                    mouseX = (std::clamp)(mouseX + units * delta.x, -mouseLimit, mouseLimit);
                    mouseY = (std::clamp)(mouseY + units * delta.y, -mouseLimit, mouseLimit);
                }
                std::printf("mouse queued x=%d y=%d\n", mouseX, mouseY);
                std::fflush(stdout);
            } else if (action == 2 || action == 6) {
                const bool previewStep = action == 2 && !report.movieRetailEnabled &&
                    (movieReplayPreview || boundary->retailPlaying);
                if (recordManual) {
                    if (!checkpoint) {
                        Note("Save a movie checkpoint with F4 and F5 before stepping.");
                        continue;
                    }
                    if (!previewStep && movieNextCursor != boundary->cursor) {
                        if (restoreHintCursor != boundary->cursor) {
                            Note("Choose a frame in the timeline and seek, or use F8 then F9 to load a checkpoint.");
                            restoreHintCursor = boundary->cursor;
                        }
                        continue;
                    }
                    if (!previewStep && boundary->cursor - checkpoint->boundary.cursor >=
                        static_cast<LONG>(jp::authoringFrameLimit)) {
                        std::printf("Movie reached %u frames. Press F10 to export or restore the checkpoint to make an alternate.\n",
                                    jp::authoringFrameLimit);
                        std::fflush(stdout);
                        continue;
                    }
                }
                const bool replaying = action == 6;
                if (replaying) {
                    if (!restoredCheckpoint || !checkpoint || boundary->cursor < checkpoint->boundary.cursor) {
                        Note("Restore the matching checkpoint before replaying a recorded step.");
                        continue;
                    }
                    const auto index = static_cast<std::size_t>(boundary->cursor - checkpoint->boundary.cursor);
                    const auto* frame = timeline.FrameAt(index, boundaryTake.value_or(timeline.branching));
                    if (!frame) {
                        Note("There is no recorded step at this cursor.");
                        continue;
                    }
                    fillReplayStep(frame->sample);
                } else if (modifiedStep) {
                    const auto modifiers = key - modifiedStepBase;
                    std::printf("step hotkey %s%s%sPage Down cursor=%ld\n", modifiers & MOD_CONTROL ? "Ctrl+" : "",
                                modifiers & MOD_ALT ? "Alt+" : "", modifiers & MOD_SHIFT ? "Shift+" : "",
                                boundary->cursor);
                    std::fflush(stdout);
                }
                if (recordManual && !replaying && !previewStep)
                    timeline.branching = boundaryTake.value_or(timeline.branching);
                armStep(*boundary, replaying, previewStep);
            } else if (action == 3 || action == 4 || action == rewindKey ||
                       action == saveDriveCheckpointKey || action == rewindDriveCheckpointKey || action == seekKey) {
                ReadProviderSlot(log, slotLogOffset, selectedSlot);
                nextSlotRefresh = 0;
                const bool explicitRetry = action == saveDriveCheckpointKey || action == rewindDriveCheckpointKey;
                unsigned slot = windowAction ? *windowAction->slot : canRewindDriveCheckpoint && !movie ? selectedSlot : 1;
                const bool targetAlternate = windowAction ? windowAction->alternate : boundaryTake.value_or(timeline.branching);
                if (explicitRetry)
                    slot = (std::max)(2u, slot);
                std::optional<LONG> seekTarget;
                if (action == seekKey) {
                    const bool startingRetake = windowAction && movie && retake;
                    if (!restoreCheckpointRng || (!startingRetake && movie) || !checkpoint) {
                        Note("Seek requires an active recording at a frozen frame.");
                        continue;
                    }
                    seekTarget = windowAction ? std::optional{windowAction->frame} : ReadSeekTarget(seekPath);
                    if (!seekTarget || (!startingRetake && static_cast<std::size_t>(*seekTarget) >
                        timeline.FrameCount(targetAlternate))) {
                        std::printf("Set a seek target between 0 and %zu with seek-jp.ps1.\n", timeline.FrameCount(targetAlternate));
                        std::fflush(stdout);
                        continue;
                    }
                    slot = windowAction ? *windowAction->slot : selectTimelineSlot(*seekTarget, selectedSlot, targetAlternate);
                    if (startingRetake)
                        seekTarget.reset();
                }
                const bool retrySlot = slot != 1;
                const bool saving = action == 3 || action == saveDriveCheckpointKey;
                const bool rewinding = action == rewindKey || action == rewindDriveCheckpointKey;
                if (saving && boundary->retailPlaying) {
                    Note("Place checkpoints before or after the in-game replay.");
                    continue;
                }
                if (!retrySlot && saving && checkpoint && checkpoint->importedInput) {
                    Note("Use F8 and F9 to replay the imported slot.");
                    continue;
                }
                if (retrySlot && ((!windowAction && !canRewindDriveCheckpoint) || !checkpoint || (movie && !windowAction) ||
                    (saving && (movieNextCursor != boundary->cursor ||
                                boundary->cursor <= checkpoint->boundary.cursor)))) {
                    Note("Save the retry checkpoint while frozen at a verified frame after the movie start.");
                    continue;
                }
                if (saving && haveArchiveSlot && slot == 2) {
                    Note("Slot 2 is reserved for archived checkpoints. Use the timeline to save a checkpoint.");
                    continue;
                }
                const auto& selected = checkpoints[slot - 1];
                if (saving && retrySlot && diskCheckpointLoads) {
                    if (slot != diskSaveSlot) {
                        std::printf("Disk checkpoint saves reuse slot %u. Select it or use Add checkpoint in the timeline.\n",
                                    diskSaveSlot);
                        std::fflush(stdout);
                        continue;
                    }
                    if (selected) {
                        const auto& snapshots = timeline.Snapshots(checkpointAlternate[slot - 1]);
                        const auto previousFrame = selected->boundary.cursor - checkpoint->boundary.cursor;
                        const auto archived = snapshots.find(previousFrame);
                        if (archived == snapshots.end() || archived->second != selected->slot) {
                            Note("The previous checkpoint is still only in the live slot. Free disk space or export the take before reusing it.");
                            if (timelineOperation)
                                cancelTimelineOperation(ui::Text(L"The previous checkpoint could not be archived.",
                                    L"上一个检查点未能归档。"));
                            continue;
                        }
                    }
                }
                if (!saving && !selected) {
                    if (retrySlot)
                        Note("Use F4 then F5 to save a retry checkpoint in the selected slot first.");
                    else
                        Note("Create a checkpoint with F4 followed by F5 before loading.");
                    continue;
                }
                if (!saving && restoreCheckpointRng && !selected->rngSeed) {
                    Note("The selected checkpoint has no verified RNG seed.");
                    continue;
                }
                if (!saving)
                    allowCheckpointFileIO();
                if (!saving && !(seekTarget && retrySlot) &&
                    FingerprintSlot(CheckpointPath(directory, slot)) != selected->slot) {
                    restoredCheckpoint = false;
                    Note("The selected slot changed or could not be read.");
                    if (seekTarget && timelineWindow)
                        timelineWindow->Notice(ui::Text(L"Checkpoint file changed or could not be read.", L"检查点文件已更改或无法读取。"));
                    continue;
                }
                if (selectedSlot != slot) {
                    std::printf("Provider is in slot %u. Use F6/F7 to select slot %u before arming.\n",
                                selectedSlot, slot);
                    std::fflush(stdout);
                    if (seekTarget && timelineWindow) {
                        timelineWindow->Notice(ui::Text(L"Use F6/F7 to select slot ", L"请按 F6/F7 选择槽 ") + std::to_wstring(slot) +
                                               ui::Text(L", then click Seek again.", L"，然后再次点击“跳转”。"));
                    }
                    continue;
                }
                const auto length = std::filesystem::file_size(log, error);
                if (error) {
                    Note("Could not read the savestate log.");
                    continue;
                }
                if (seekTarget) {
                    rewindFrames = seekTarget;
                    rewindAlternate = targetAlternate;
                    seeking = true;
                    if (timelineWindow)
                        timelineWindow->Notice({});
                    std::printf(windowAction ? "Timeline requested frame %ld using slot %u.\n" :
                        "Seek armed to frame %ld. Press F9 in slot %u now.\n", *seekTarget, slot);
                    std::fflush(stdout);
                } else if (rewinding) {
                    const auto frames = boundary->cursor - checkpoint->boundary.cursor;
                    if (movieNextCursor != boundary->cursor || frames <= 0 ||
                        !timeline.FrameAt(static_cast<std::size_t>(frames - 1), targetAlternate)) {
                        Note("There is no verified frame to rewind from this boundary.");
                        continue;
                    }
                    const auto target = frames - 1;
                    if (retrySlot) {
                        const auto start = selected->boundary.cursor - checkpoint->boundary.cursor;
                        if (target < start || (!timeline.SharedBoundary(start) &&
                            checkpointAlternate[slot - 1] != targetAlternate)) {
                            Note("Select an earlier checkpoint from this take to rewind.");
                            continue;
                        }
                    }
                    rewindFrames = target;
                    rewindAlternate = targetAlternate;
                    std::printf("Rewind armed to frame %ld. Press F9 in slot %u now.\n",
                                *rewindFrames, slot);
                    std::fflush(stdout);
                }
                operationSlot = slot;
                providerOffset = static_cast<std::streamoff>(length);
                requested = *boundary;
                traceBegin = jp::Read(report.rngTraceWriteCount);
                InterlockedExchange(&report.rngTraceActive, jp::Read(report.rngTraceInstalled) ?
                                                           jp::RngTraceInterval : jp::RngTraceOff);
                if (!(saving && retrySlot)) {
                    restoredCheckpoint = false;
                    movieNextCursor.reset();
                    mouseX = mouseY = 0;
                    lastAmmoSpent = 0;
                    shotCadence = {};
                    hudInput.reset();
                }
                pending = saving ? Save : Load;
                if (saving && retrySlot)
                    timeline.branching = targetAlternate;
                deadline = GetTickCount64() + 20'000;
                if (windowAction && !providerKey.Start(static_cast<WORD>(saving ? VK_F5 : VK_F9), window, GetTickCount64())) {
                    FinishRngInterval(report, "cancel", traceBegin, requested, nullptr, nullptr);
                    pending = None;
                    cancelTimelineOperation(ui::Text(L"Could not send the checkpoint key.", L"无法发送检查点按键。"));
                } else if (windowAction && !saving) {
                    timelineLoadRequested = true;
                }
                if (!rewindFrames && !windowAction) {
                    std::printf("%s armed. Press F%u in slot %u now.\n",
                                saving ? (retrySlot ? "Drive checkpoint" : "Save") :
                                         (retrySlot ? "Checkpoint seek" : "Load"),
                                saving ? 5u : 9u, slot);
                    std::fflush(stdout);
                }
            }
        }
        if (automaticCommand && timelineOperation && pending == None)
            cancelTimelineOperation(ui::Text(L"Checkpoint action was rejected. Check the control log.", L"检查点操作被拒绝，请查看控制日志。"));
        if (review && pending == None) {
            const auto cursor = boundary && checkpoint ? boundary->cursor - checkpoint->boundary.cursor : -1;
            const auto* next = cursor >= 0 && cursor < review->end && !review->stop && focused ?
                timeline.FrameAt(static_cast<std::size_t>(cursor), review->alternate) : nullptr;
            if (next && movieNextCursor == boundary->cursor) {
                fillReplayStep(next->sample);
                armStep(*boundary, true, false);
            } else {
                const bool complete = cursor == review->end && boundary && movieNextCursor == boundary->cursor;
                const auto seconds = std::chrono::duration<double>(RecordingClock::now() - review->started).count();
                std::printf("timeline review %s frame=%ld frames=%ld seconds=%.3f fps=%.2f\n",
                    complete ? "complete" : "stopped", cursor, review->end, seconds,
                    seconds > 0 && cursor >= review->start ? (cursor - review->start) / seconds : 0.0);
                std::fflush(stdout);
                if (timelineWindow)
                    timelineWindow->Notice(!review->failure.empty() ? review->failure :
                        complete ? ui::Text(L"Review complete.", L"回放完成。") :
                        ui::Text(L"Review stopped.", L"回放已停止。"));
                InterlockedIncrement(&report.controlContinuousEpoch);
                review.reset();
            }
        }
        if (waitForPageDownRelease && !(GetAsyncKeyState(stepVk) & 0x8000))
            waitForPageDownRelease = false;
        if (continuous && pending == None) {
            if (!boundary || movieNextCursor != boundary->cursor ||
                continuous->timerFrame != boundary->timerFrame || continuous->milliseconds != boundary->milliseconds ||
                continuous->clockRemainder != boundary->clockRemainder ||
                GetForegroundWindow() != window)
                requestRecordingStop("gameplay boundary lost", true);
            if (continuous->lastFrame >= static_cast<LONG>(jp::authoringFrameLimit))
                requestRecordingStop("movie frame limit reached", false);
            const auto now = RecordingClock::now();
            if (continuous->stopReason) {
                const bool step = continuous->stepAfterStop && !continuous->needsRestore &&
                    continuous->lastFrame < static_cast<LONG>(jp::authoringFrameLimit);
                const auto frames = continuous->lastFrame - continuous->startFrame;
                const auto seconds = std::chrono::duration<double>(now - continuous->started).count();
                std::printf("continuous recording stopped movieFrame=%ld frames=%ld seconds=%.3f fps=%.2f reason=%s\n",
                            continuous->lastFrame, frames, seconds, seconds > 0 ? frames / seconds : 0.0,
                            continuous->stopReason);
                std::fflush(stdout);
                if (continuous->needsRestore) {
                    movieNextCursor.reset();
                    restoredCheckpoint = false;
                    shotCadence = {};
                    Note("Restore a checkpoint or seek to a recorded frame before resuming authoring.");
                }
                InterlockedIncrement(&report.controlContinuousEpoch);
                continuous.reset();
                if (step)
                    armStep(*boundary, false, false);
            } else if (boundary) {
                armStep(*boundary, false, false);
            }
        }
        if (hud && !quit) {
            const auto now = GetTickCount64();
            if (showDesktopTools && now >= nextSlotRefresh) {
                nextSlotRefresh = now + 100;
                ReadProviderSlot(log, slotLogOffset, selectedSlot);
                std::error_code slotError;
                const bool exists = std::filesystem::exists(CheckpointPath(directory, selectedSlot), slotError);
                slotHasFile = slotError ? std::nullopt : std::optional{exists};
            }
            if (boundary && movieNextCursor == boundary->cursor)
                restoreHintCursor.reset();
            const bool retaking = retake && pending == Drive;
            LONG frame = -1;
            if (continuous)
                frame = continuous->lastFrame;
            else if (retaking)
                frame = std::clamp(batchOffset + jp::Read(report.played), 0L, static_cast<LONG>(clockPreviewFrame));
            else if (checkpoint && (movieNextCursor || pending == Rewind || review))
                frame = jp::Read(report.controlCursor) - checkpoint->boundary.cursor;
            HudPhase phase = HudPhase::Frozen;
            switch (pending) {
            case Step: case ReplayStep: phase = HudPhase::Stepping; break;
            case Save: phase = HudPhase::SaveArmed; break;
            case FinishSave: phase = HudPhase::Saving; break;
            case Load: phase = HudPhase::LoadArmed; break;
            case FinishLoad: case AwaitCursor: phase = HudPhase::Loading; break;
            case Rewind: phase = HudPhase::Rewinding; break;
            default:
                if (jp::Read(report.command) == jp::Run)
                    phase = HudPhase::Running;
                else if (!boundary)
                    phase = HudPhase::NeedGameplay;
                else if (movieReplayPreview || (boundary->retailPlaying && movieNextCursor != boundary->cursor))
                    phase = HudPhase::ReplayPreview;
                else if (boundary->retailPlaying)
                    phase = HudPhase::RetailPlayback;
                else if (!checkpoint)
                    phase = HudPhase::NeedCheckpoint;
                else if (movieNextCursor != boundary->cursor)
                    phase = HudPhase::NeedRestore;
                else if (frame >= static_cast<LONG>(jp::authoringFrameLimit))
                    phase = HudPhase::FrameLimit;
                break;
            }
            if (retaking)
                phase = HudPhase::Retaking;
            else if (continuous)
                phase = HudPhase::Recording;
            const auto alternateFrames = timeline.branch.empty() ? 0 : *timeline.branchStart + timeline.branch.size();
            if (boundary) {
                telemetry = {boundary->cursor, boundary->timerFrame, boundary->player, boundary->memory,
                    lastAmmoSpent, shotCadence.Timing(), boundary->retailPlaying};
            } else if (!IsStep(pending)) {
                if (const auto live = ReadLiveTelemetry(report); live &&
                    (jp::Read(report.command) == jp::Run || pending == Drive || pending == Rewind))
                    telemetry = *live;
                else if (!continuous && !review)
                    telemetry = {};
            }
            std::optional<jp::PickupCycle> pickupCycle;
            if (telemetry.player.valid)
                pickupCycle = jp::PickupPhases(static_cast<DWORD>(telemetry.timerFrame));
            const auto frames = checkpointFrames();
            static std::wstring lastScriptCommands;
            std::wstring scriptCommandsText = lastScriptCommands;
            if (telemetryHud->Visible() && boundary && !continuous && !review && loggedMemoryCursor != boundary->cursor) {
                PrintMemoryTelemetry(*boundary);
                if (jp::Read(report.traceScriptCommands))
                    std::printf(" scriptcmd diag calls=%ld used=%ld hooks=%x\n",
                                static_cast<long>(jp::Read(report.scriptCommandCalls)),
                                static_cast<long>(jp::Read(report.scriptCommandListsUsed)),
                                report.missionScriptHooks);
                if (auto formatted = FormatScriptCommands(report); !formatted.empty())
                    lastScriptCommands = std::move(formatted);
                scriptCommandsText = lastScriptCommands;
                loggedMemoryCursor = boundary->cursor;
            } else if (!telemetryHud->Visible() || (!boundary && !continuous)) {
                loggedMemoryCursor.reset();
            }
            const auto seekFrame = seeking ? rewindFrames : std::nullopt;
            const auto armedSlot = pending == Save || pending == Load ? std::optional{operationSlot} : std::nullopt;
            const ControlHudState hudState{phase, frame,
                mouseX, mouseY, queuedMouse && !continuous, canToggleMouse, canRewind,
                timelineWindow ? std::nullopt : hudInput, seekFrame, canRecordContinuously,
                {selectedSlot, slotHasFile, armedSlot, frames[selectedSlot - 1]}};
            const auto layout = showDesktopTools ? desktopTools.Update(window, hudState, timelineWindow.has_value()) :
                                                   TasWindowLayout{};
            if (timelineWindow) {
                const bool hasAlternate = alternateFrames > 0;
                const bool viewedAlternate = review ? review->alternate : timelineWindow->ViewedAlternate(hasAlternate);
                const auto length = retaking ? static_cast<LONG>(clockPreviewFrame) :
                    static_cast<LONG>(timeline.FrameCount(viewedAlternate));
                const auto selected = retaking ? -1L : timelineWindow->SelectedFrame(
                    frame < 0 && checkpoint && !length ? 0 : frame, length);
                const auto* entry = selected > 0 ? timeline.FrameAt(static_cast<std::size_t>(selected - 1),
                    viewedAlternate) : nullptr;
                const bool idle = gameFocused && !continuous && !review && !timelineOperation && pending == None && !movie;
                const bool frozen = idle && boundary;
                const bool canSavePoint = frozen && !boundary->retailPlaying;
                const bool seekingEnabled = frozen && restoreCheckpointRng && checkpoint;
                const auto& markers = timeline.Checkpoints(viewedAlternate);
                std::vector<LONG> visibleCheckpoints;
                if (checkpoint) {
                    visibleCheckpoints.reserve(markers.size() + 1);
                    visibleCheckpoints.push_back(0);
                    visibleCheckpoints.insert(visibleCheckpoints.end(), markers.begin(), markers.upper_bound(length));
                }
                timelineWindow->Update({frame, length, selected, std::move(visibleCheckpoints), seekFrame,
                    entry ? std::optional{frameInput(selected, entry->sample)} : std::nullopt,
                    seekingEnabled, pending == Load && !timelineOperation, continuous.has_value(),
                    phase == HudPhase::NeedRestore, retaking, canSavePoint && !checkpoint, seekingEnabled,
                    (seekingEnabled && selected > 0 && (!entry || entry->sample.retail.modeAfter == 0)) ||
                        (canSavePoint && (!checkpoint || movieNextCursor == boundary->cursor) && !length),
                    seekingEnabled && length > 0, review.has_value(), idle && !timeline.original.empty(), hasAlternate},
                    layout.timeline, gameFocused);
            }
            hud->Update(hudState, layout.controls, layout.compact, gameFocused);
            telemetryHud->Update({phase, frame, telemetry.player, telemetry.ammoSpent, telemetry.shotTiming,
                pickupCycle, cutscene, telemetry.memory, scriptCommandsText}, layout.telemetry, gameFocused);
        }
        if (confineCursor || lockStepCursor) {
            const auto command = jp::Read(report.command);
            const bool playing = command == jp::Run || (continuous && !continuous->stopReason);
            const bool stepping = !continuous && !review &&
                ((command == jp::Freeze && boundary.has_value()) || IsStep(pending));
            cursorConfinement.Update(window, focused && !quit &&
                ((confineCursor && playing) || (lockStepCursor && stepping)), lockStepCursor && stepping);
        }
        if (continuous || review) {
            LARGE_INTEGER due{};
            due.QuadPart = -10'000; // Check for the game's acknowledgement after 1 ms.
            if (recordingTimer && SetWaitableTimer(recordingTimer, &due, 0, nullptr, nullptr, FALSE))
                MsgWaitForMultipleObjectsEx(1, &recordingTimer, 8, QS_HOTKEY, MWMO_INPUTAVAILABLE);
            else
                Sleep(1);
        } else {
            Sleep(10);
        }
    }
    const bool gameClosed = !quit && (!IsWindow(window) ||
        (gameProcess && WaitForSingleObject(gameProcess.get(), 0) == WAIT_OBJECT_0));
    if (gameClosed) {
        DWORD exitCode = STILL_ACTIVE;
        if (gameProcess)
            GetExitCodeProcess(gameProcess.get(), &exitCode);
        std::printf("Game closed pid=%lu pending=%u lastCursor=%ld processExit=", gamePid,
            static_cast<unsigned>(pending), jp::Read(report.controlCursor));
        if (exitCode == STILL_ACTIVE)
            Note("unavailable");
        else {
            std::printf("0x%08lx\n", exitCode);
            std::fflush(stdout);
        }
    }
    if (confineCursor || lockStepCursor)
        cursorConfinement.Update(window, false);
    if (pending != None)
        passed = false;
    InterlockedExchange(&report.rngTraceActive, 0);
    InterlockedExchange(&report.controlForceSample, 0);
    InterlockedExchange(&report.controlRecordKeys, 0);
    InterlockedExchange(&report.controlContinuousEpoch, 0);
    InterlockedExchange(&report.liveTelemetryEnabled, 0);
    InterlockedCompareExchange(&report.controlRestorePending, jp::RestoreIdle, jp::RestoreQueued);
    InterlockedExchange(&report.command, jp::Run);
    InterlockedCompareExchange(&report.rngTraceActive, jp::RngTraceOff, jp::RngTracePlayback);
    InterlockedExchange(&report.controlActive, 0);
    PrintRetailReplayEvents(report, replayEventsLogged);
    if (const auto dropped = jp::Read(report.retailReplayDropped))
        std::printf("retail replay events dropped=%ld\n", dropped);
    hud.reset();
    if (recordingTimer)
        CloseHandle(recordingTimer);
    UnregisterKeys();
    const bool haveRecording = recordDrive ? driveMovie.has_value() : !timeline.original.empty();
    const bool recoverRecording = gameClosed && recordManual && !movie && haveRecording;
    if (quit && pending == None && movieSettings && !movie && !haveRecording)
        Note("No verified movie frames were recorded.");
    if (((quit && pending == None) || recoverRecording) && movieSettings && !movie && haveRecording) {
        try {
            if (recoverRecording)
                Note("Game closed during authoring. Exporting completed movie frames and checkpoints.");
            const auto portable = ReadCheckpoint(exportPath);
            if (!checkpoint || !checkpoint->rngSeed || !portable || portable->slot != checkpoint->slot ||
                portable->rngSeed != checkpoint->rngSeed || !SameTime(portable->boundary, checkpoint->boundary) ||
                portable->boundary.cursor != checkpoint->boundary.cursor ||
                portable->boundary.clockRemainder != checkpoint->boundary.clockRemainder ||
                portable->boundary.cdLastSectorValid != checkpoint->boundary.cdLastSectorValid ||
                (portable->boundary.cdLastSectorValid &&
                 portable->boundary.cdLastSector != checkpoint->boundary.cdLastSector) ||
                portable->importedInput != checkpoint->importedInput.value_or(FingerprintInput(checkpoint->boundary.input)) ||
                FingerprintSlot(slotPath) != checkpoint->slot)
                throw std::runtime_error("Recorded movie requires the matching saved checkpoint and metadata");
            if (driveMovie) {
                jp::WriteMovieFile(directory / L"movie.vctas", *driveMovie);
                std::printf("movie saved file=movie.vctas frames=%zu\n", driveMovie->frames.size());
            } else {
                ExportTimeline(directory, timeline, *movieSettings, *checkpoint, exportTake);
                if (!recoverRecording)
                    MessageBeep(MB_OK);
            }
        } catch (const std::exception& failure) {
            std::printf("movie export failed: %s\n", failure.what());
            passed = false;
        }
    }
    if (jp::Read(report.constantRng))
        std::printf("constant rng summary: reseeds=%ld seed=%lu\n",
                    static_cast<long>(jp::Read(report.rngReseeds)),
                    static_cast<unsigned long>(jp::constantRngSeed));
    std::printf("Control summary: steps=%u saves=%u loads=%u issues=%s\n",
                steps, saves, loads, passed ? "no" : "yes");
    std::printf("Timeline summary: original=%zu branch=%zu replayed=%u differing=%u\n",
                timeline.original.size(), timeline.branch.size(), replayed, replayDifferences);
    if (!driveTrace.empty() || batchFrames)
        std::printf("Drive summary: started=%u completed=%u\n", drivePass, completedDrives);
    Note("Control ended.");
    return passed;
}
