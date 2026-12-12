#include "jp_probe.h"
#include "probe_control.h"

#include <bit>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <filesystem>
#include <fstream>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <type_traits>
#include <vector>

namespace {
struct WindowSearch { DWORD pid, thread; HWND window; const wchar_t* imagePath; };

bool MatchesImage(DWORD pid, const wchar_t* expected) {
    const auto process = OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid);
    if (!process)
        return false;
    wchar_t path[32768];
    DWORD size = static_cast<DWORD>(std::size(path));
    const bool matches = QueryFullProcessImageNameW(process, 0, path, &size) &&
                         CompareStringOrdinal(path, static_cast<int>(size), expected, -1, TRUE) == CSTR_EQUAL;
    CloseHandle(process);
    return matches;
}

BOOL CALLBACK FindGameWindow(HWND window, LPARAM value) {
    auto& search = *reinterpret_cast<WindowSearch*>(value);
    DWORD pid;
    DWORD thread = GetWindowThreadProcessId(window, &pid);
    if (!thread || (!search.imagePath && (pid != search.pid || !IsWindowVisible(window))))
        return TRUE;
    wchar_t title[64];
    if (GetWindowTextW(window, title, 64) && std::wcscmp(title, L"GTA: Vice City") == 0) {
        if (search.imagePath && !MatchesImage(pid, search.imagePath))
            return TRUE;
        search.pid = pid;
        search.thread = thread;
        search.window = window;
        return FALSE;
    }
    return TRUE;
}

template <class Predicate>
bool Wait(Predicate done, DWORD timeoutMs) {
    const auto start = GetTickCount64();
    do {
        if (done())
            return true;
        Sleep(5);
    } while (GetTickCount64() - start < timeoutMs);
    return false;
}

void Print(const char* label, jp::Report& report) {
    std::printf("%s idle=%ld frontend=%ld skipped=%ld completed=%ld world=%ld messages=%ld "
                "idleOrder=%lX frontendOrder=%lX timerFrame=%ld gameMs=%ld\n",
                label, jp::Read(report.idleCalls), jp::Read(report.frontendCalls),
                jp::Read(report.skipped), jp::Read(report.completed), jp::Read(report.worldCalls),
                jp::Read(report.messages),
                static_cast<unsigned long>(jp::Read(report.idleOrder)),
                static_cast<unsigned long>(jp::Read(report.frontendOrder)),
                jp::Read(report.timerFrames), jp::Read(report.milliseconds));
}

bool Prove(jp::Report& report, HWND window, bool virtualClock) {
    if (!Wait([&] { return jp::Read(report.worldCalls) > 0; }, 2000)) {
        std::fputs("Enter active gameplay before running the freeze/step proof.\n", stderr);
        return false;
    }
    const auto skipped = jp::Read(report.skipped);
    InterlockedExchange(&report.commandDeadline, static_cast<LONG>(GetTickCount() + 6000));
    InterlockedExchange(&report.command, jp::Freeze);
    if (!Wait([&] { return jp::Read(report.skipped) > skipped; }, 2000))
        return false;
    Print("freeze-begin", report);
    const auto world = jp::Read(report.worldCalls);
    const auto completed = jp::Read(report.completed);
    const auto frames = jp::Read(report.timerFrames);
    const auto ms = jp::Read(report.milliseconds);
    DWORD_PTR messageResult;
    if (!SendMessageTimeoutW(window, WM_NULL, 0, 0, SMTO_ABORTIFHUNG, 500, &messageResult))
        return false;
    InterlockedIncrement(&report.messages);
    Sleep(300);
    Print("freeze-end", report);
    if (jp::Read(report.worldCalls) != world || jp::Read(report.completed) != completed ||
        jp::Read(report.timerFrames) != frames || jp::Read(report.milliseconds) != ms)
        return false;
    if (virtualClock) {
        const DWORD delays[]{80, 530};
        for (const auto delay : delays) {
            const auto before = jp::Read(report.completed);
            const auto timeBefore = jp::Read(report.milliseconds);
            const auto samples = jp::Read(report.clockSamples);
            const auto rejected = jp::Read(report.clockRejected);
            const auto scaleBefore = jp::Read(report.timeScaleBits);
            Sleep(delay);
            InterlockedExchange(&report.command, jp::ClockStep);
            if (!Wait([&] { return jp::Read(report.completed) > before ||
                                   jp::Read(report.clockRejected) != rejected; }, 1000))
                return false;
            if (jp::Read(report.clockRejected) != rejected) {
                std::fputs("The JP gameplay clock call is unavailable for stepping.\n", stderr);
                return false;
            }
            const auto ticks = jp::Read(report.clockTicks);
            const auto divisor = jp::Read(report.ticksPerMs);
            const auto delta = jp::Read(report.milliseconds) - timeBefore;
            const auto scale = std::bit_cast<float>(jp::Read(report.timeScaleBits));
            const auto step = std::bit_cast<float>(jp::Read(report.timeStepBits));
            if (!divisor)
                return false;
            const double unscaledMs = static_cast<double>(ticks) / divisor;
            std::printf("clock-step extraHoldMs=%lu unscaledMs=%.6f gameDelta=%ld scale=%.4f timeStep=%.6f\n",
                        delay, unscaledMs, delta, scale, step);
            if (jp::Read(report.clockSamples) != samples + 1 ||
                jp::Read(report.completed) != before + 1 ||
                jp::Read(report.timeScaleBits) != scaleBefore ||
                std::abs(unscaledMs - 1000.0 / 30.0) > 1.0 / divisor ||
                !std::isfinite(scale) || !std::isfinite(step) ||
                std::abs(step - unscaledMs * scale / 20.0) > 0.001 ||
                std::abs(delta - std::floor(unscaledMs * scale)) > 1)
                return false;
        }
    } else {
        InterlockedExchange(&report.command, jp::Step);
        if (!Wait([&] { return jp::Read(report.completed) > completed; }, 2000))
            return false;
    }
    Sleep(300);
    Print("step-end", report);
    const auto updates = virtualClock ? 2 : 1;
    return jp::Read(report.worldCalls) == world + updates &&
           jp::Read(report.completed) == completed + updates &&
           jp::Read(report.timerFrames) == frames + updates &&
           jp::Read(report.command) == jp::Freeze &&
           jp::Read(report.idleOrder) == 0x123456;
}

template <std::size_t Size>
void WriteInput(const std::array<std::uint8_t, Size>& input) {
    constexpr char hex[] = "0123456789abcdef";
    char output[2 * Size];
    for (std::size_t i = 0; i < Size; ++i) {
        output[2 * i] = hex[input[i] >> 4];
        output[2 * i + 1] = hex[input[i] & 15];
    }
    std::putchar('\t');
    std::fwrite(output, 1, sizeof output, stdout);
}

bool RecordInput(jp::Report& report) {
    if (jp::Read(report.command) != jp::Run || jp::Read(report.playbackError) == 3) {
        std::fputs("The input buffer is unavailable. Restart the game if playback timed out.\n", stderr);
        return false;
    }
    InterlockedExchange(&report.captureState, jp::CaptureRequest);
    if (!Wait([&] { return jp::Read(report.inputCount) > 0 &&
                          jp::Read(report.captureState) == jp::CaptureActive; }, 1500)) {
        InterlockedExchange(&report.captureState, jp::CaptureStop);
        std::fputs("The pad update did not acknowledge input capture.\n", stderr);
        return false;
    }
    const DWORD timeout = report.inputs[0].frontend ? 8000 : 36'000;
    Wait([&] { return jp::Read(report.inputCount) >= jp::captureLimit; }, timeout);
    InterlockedExchange(&report.captureState, jp::CaptureStop);
    if (!Wait([&] { return jp::Read(report.captureState) == jp::CaptureIdle; }, 1500)) {
        std::fputs("The pad update did not finish input capture.\n", stderr);
        return false;
    }
    const auto count = jp::Read(report.inputCount);
    std::puts(jp::inputHeader);
    for (LONG i = 0; i < count; ++i) {
        const auto& frame = report.inputs[i];
        const auto& input = frame.input;
        std::printf("%u\t%s\t%u\t%u", frame.timerFrame, frame.frontend ? "frontend" : "idle",
                    static_cast<unsigned>(frame.userPause), static_cast<unsigned>(frame.codePause));
        WriteInput(input.keyboardOld);
        WriteInput(input.keyboardNew);
        WriteInput(input.mouseOld);
        WriteInput(input.mouseNew);
        WriteInput(input.controllerOld);
        WriteInput(input.controllerNew);
        std::putchar('\n');
    }
    return count > 0 && std::fflush(stdout) == 0;
}

} // namespace

template <std::size_t Size>
bool ReadInput(std::string_view field, std::array<std::uint8_t, Size>& input) {
    if (field.size() != 2 * input.size())
        return false;
    for (std::size_t i = 0; i < Size; ++i) {
        const auto first = field.data() + 2 * i;
        const auto result = std::from_chars(first, first + 2, input[i], 16);
        if (result.ec != std::errc{} || result.ptr != first + 2)
            return false;
    }
    return true;
}

bool ReadTrace(const wchar_t* path, std::vector<jp::InputSample>& frames, std::size_t maxFrames) {
    std::ifstream stream{std::filesystem::path(path)};
    std::string line;
    if (!std::getline(stream, line) || line != jp::inputHeader)
        return false;
    while (std::getline(stream, line)) {
        std::array<std::string_view, 10> fields;
        std::string_view rest = line;
        for (std::size_t i = 0; i < fields.size(); ++i) {
            const auto tab = rest.find('\t');
            if ((tab == std::string_view::npos) != (i == fields.size() - 1))
                return false;
            fields[i] = rest.substr(0, tab);
            if (tab != std::string_view::npos)
                rest.remove_prefix(tab + 1);
        }
        if (fields[0].empty() || fields[1] != "idle" || fields[2] != "0" ||
            fields[3] != "0" || frames.size() == maxFrames)
            return false;
        jp::InputSample sample{};
        const auto end = fields[0].data() + fields[0].size();
        const auto index = std::from_chars(fields[0].data(), end, sample.timerFrame);
        auto& input = sample.input;
        if (index.ec != std::errc{} || index.ptr != end ||
            !ReadInput(fields[4], input.keyboardOld) || !ReadInput(fields[5], input.keyboardNew) ||
            !ReadInput(fields[6], input.mouseOld) || !ReadInput(fields[7], input.mouseNew) ||
            !ReadInput(fields[8], input.controllerOld) || !ReadInput(fields[9], input.controllerNew) ||
            !jp::FiniteMouseAxes(input.mouseOld) || !jp::FiniteMouseAxes(input.mouseNew))
            return false;
        if (!frames.empty()) {
            const auto& last = frames.back();
            if (sample.timerFrame != last.timerFrame + 1 ||
                input.keyboardOld != last.input.keyboardNew ||
                input.mouseOld != last.input.mouseNew ||
                input.controllerOld != last.input.controllerNew)
                return false;
        }
        frames.push_back(sample);
    }
    return stream.eof() && !stream.bad() && !frames.empty();
}

bool ReadTrace(const wchar_t* path, std::vector<jp::InputSample>& frames) {
    return ReadTrace(path, frames, jp::captureLimit);
}

namespace {

void WriteState(std::FILE* output, const char* label, LONG cursor, const jp::PlayerState& state,
                const jp::PlayerState* origin) {
    const auto digest = jp::GameplayDigest(state);
    std::fprintf(output, "%s %ld %016llx timer=%lu gameMs=%lu position=(%.4f, %.4f, %.4f) "
                "vehicle=%lu vehiclePosition=(%.4f, %.4f, %.4f) population=%ld",
                label, cursor, static_cast<unsigned long long>(digest), state.timerFrame,
                state.gameMs, state.matrix[9], state.matrix[10], state.matrix[11],
                state.vehicleModel, state.vehicleMatrix[9], state.vehicleMatrix[10],
                state.vehicleMatrix[11], state.populationBranch);
    if (origin) {
        const auto relative = jp::GameplayDigest(state, origin->timerFrame, origin->gameMs);
        std::fprintf(output, " relativeDigest=%016llx relativeFrame=%lu relativeMs=%lu",
                     static_cast<unsigned long long>(relative), state.timerFrame - origin->timerFrame,
                     state.gameMs - origin->gameMs);
    }
    auto diagnostic = [output](const char* phase, const jp::WorldDiagnostic& sample) {
        if (sample.rngValid)
            std::fprintf(output, " rng%s=%08lx", phase, sample.rngSeed);
        else
            std::fprintf(output, " rng%s=unavailable", phase);
        const auto& peds = sample.pedestrians;
        if (peds.valid) {
            std::fprintf(output, " peds%s=%016llx pedsCount%s=%lu pedsNear%s=%lu", phase,
                         static_cast<unsigned long long>(peds.hash), phase, peds.active, phase, peds.nearby);
        } else {
            std::fprintf(output, " peds%s=unavailable", phase);
        }
        std::fprintf(output, " traffic%s=%016llx near%s=%lu:%lu:%lu:%.3f contacts%s=%016llx count%s=%lu vehicleContact%s=%lu",
                    phase, static_cast<unsigned long long>(sample.trafficHash),
                    phase, sample.nearbyVehicles, sample.nearestVehicle, sample.nearestModel,
                    std::sqrt(sample.nearestDistanceSquared),
                    phase, static_cast<unsigned long long>(sample.contactHash),
                    phase, sample.contactCount, phase, sample.firstVehicleContact);
    };
    if (cursor >= 0)
        diagnostic("Pre", state.beforeWorld);
    diagnostic("Post", state.afterIdle);
    std::fputc('\n', output);
}
}

void PreparePlayback(jp::Report& report, std::span<const jp::InputSample> trace, LONG restoreMs,
                     unsigned rngFrame, jp::PedStreamOptions streaming, unsigned ioLimit, bool retailTest) {
    report.playbackRng = {};
    report.playbackRng.frame = rngFrame;
    report.traceFirstRngMismatch = false;
    report.foundRngMismatch = false;
    report.playbackExtraTimerTicks = 0;
    InterlockedExchange(&report.previewBlurSkipped, 0);
    report.playbackTimerMismatch = {};
    for (auto& timer : report.playbackTimers)
        timer.capture = false;
    for (auto& wanted : report.playbackWanted)
        wanted.captured = false;
    for (auto& gameplay : report.playbackGameplay) {
        gameplay.captured = 0;
        auto& physics = gameplay.physics;
        physics.count = physics.dropped = 0;
        physics.captured = false;
        auto& scripts = gameplay.scripts;
        scripts.count = scripts.dropped = 0;
        scripts.captured = false;
    }
    for (auto& audio : report.playbackMissionAudio) {
        audio.count = 0;
        audio.dropped = 0;
        audio.mismatch = jp::MissionAudioMismatch::None;
        audio.mismatchCall = 0;
    }
    for (auto& engine : report.playbackEngineAudio)
        engine = {};
    report.retailTest.active = retailTest;
    if (retailTest) {
        report.retailTest.writeOpened = false;
        report.retailTest.readOpened = false;
        for (auto& sample : report.retailTest.frames)
            sample = {};
    }
    auto& stream = report.pedStream;
    stream.mode = streaming.frame ? streaming.mode : jp::PedStreamMode::Calls;
    stream.target = streaming.frame ? streaming.frame : rngFrame;
    stream.secondTarget = streaming.secondFrame;
    stream.limit = stream.target && stream.mode != jp::PedStreamMode::Once ?
        (std::min)(stream.target + 2, static_cast<unsigned>(trace.size())) : 0;
    if (stream.mode == jp::PedStreamMode::Gate)
        stream.limit = (std::max)(stream.target, stream.secondTarget);
    stream.hookMask = 0;
    stream.sampledInitial = false;
    stream.sampledTarget = false;
    report.streamIo.limit = ioLimit;
    report.streamIo.hookMask = 0;
    report.streamIo.count = 0;
    report.streamIo.dropped = 0;
    report.streamIo.selectionCount = 0;
    report.streamIo.emptySelections = 0;
    report.streamIo.selectionsDropped = 0;
    report.streamIo.firstNormalReadFrame = 0;
    for (std::size_t i = 0; i < trace.size(); ++i)
        report.inputs[i] = trace[i];
    InterlockedExchange(&report.played, 0);
    InterlockedExchange(&report.verified, 0);
    InterlockedExchange(&report.playbackError, 0);
    InterlockedExchange(&report.playbackDone, 0);
    InterlockedExchange(&report.armed, 0);
    InterlockedExchange(&report.restored, 0);
    InterlockedExchange(&report.beforeRestoreSeedValid, 0);
    InterlockedExchange(&report.startup.started, 0);
    InterlockedExchange(&report.restoreGameMs, restoreMs);
    InterlockedExchange(&report.playbackCount, static_cast<LONG>(trace.size()));
}

void WriteRetailTimer(std::FILE* output, LONG movieFrame, const jp::RetailTimerStep& timer) {
    if (!timer.capture)
        return;
    const auto captured = std::min<DWORD>(timer.updates, jp::retailTimerCapacity);
    std::fprintf(output, "timer trace movieFrame=%ld calls=%lu captured=%lu ordered=%u",
                 movieFrame, timer.updates, captured, static_cast<unsigned>(timer.ordered));
    if (timer.reachedWorld)
        std::fprintf(output, " callsBeforeWorld=%lu worldStepBits=%08lx",
                     timer.updatesBeforeWorld, timer.worldStepBits);
    std::fputc('\n', output);
    for (DWORD i = 0; i < captured; ++i) {
        const auto& sample = timer.samples[i];
        const auto clock = sample.virtualClock ? "virtual" : sample.tracedClock ? "trace" : "retail";
        std::fprintf(output, "timer sample movieFrame=%ld call=%lu site=%08lx clock=%s "
                     "ticks=%lu ticksPerMs=%lu scaleBits=%08lx timerBefore=%lu msBefore=%lu",
                     movieFrame, i + 1, sample.site, clock,
                     sample.elapsedTicks, sample.ticksPerMs, sample.timeScaleBits, sample.frameBefore, sample.msBefore);
        if (sample.site)
            std::fprintf(output, " timerAfter=%lu msAfter=%lu stepBits=%08lx",
                         sample.frameAfter, sample.msAfter, sample.timeStepBits);
        std::fputc('\n', output);
    }
}

bool ReadRetailClockFrame(std::istream& input, const std::string& header, DWORD frame, jp::RetailClockFrame& clock) {
    DWORD movieFrame, captured, ordered;
    if (sscanf_s(header.c_str(), "timer trace movieFrame=%lu calls=%lu captured=%lu ordered=%lu",
                 &movieFrame, &clock.count, &captured, &ordered) != 4 || movieFrame != frame ||
        captured != clock.count || ordered != 1 || !clock.count || clock.count > jp::retailTimerCapacity)
        return false;
    std::string line;
    for (DWORD call = 0; call < clock.count; ++call) {
        auto& sample = clock.calls[call];
        DWORD callNumber;
        char source[8]{};
        if (!std::getline(input, line) ||
            sscanf_s(line.c_str(), "timer sample movieFrame=%lu call=%lu site=%lx clock=%7s ticks=%lu ticksPerMs=%lu",
                     &movieFrame, &callNumber, &sample.site, source, static_cast<unsigned>(std::size(source)),
                     &sample.ticks, &sample.ticksPerMs) != 6 || movieFrame != frame || callNumber != call + 1 ||
            !jp::ValidClockCall(sample, call == 0))
            return false;
        const std::string_view mode(source);
        if (call == 0 ? mode != "virtual" : (mode != "retail" && mode != "trace"))
            return false;
    }
    return true;
}

bool WritePlayback(std::FILE* output, jp::Report& report, bool align, bool relative, LONG firstFrame, LONG totalFrames) {
    const auto played = jp::Read(report.played);
    const auto verified = jp::Read(report.verified);
    const auto error = jp::Read(report.playbackError);
    const auto expected = jp::Read(report.playbackCount);
    const bool complete = !error && jp::Read(report.playbackDone) && played == expected && verified == played;
    if (!totalFrames || !complete || firstFrame + played == totalFrames)
        std::fprintf(output, "playback frames=%ld verified=%ld expected=%ld error=%ld\n",
                     firstFrame + played, firstFrame + verified, totalFrames ? totalFrames : expected, error);
    if (align && jp::Read(report.beforeRestoreSeedValid))
        std::fprintf(output, "beforeRestore rng=%08lx\n",
                     static_cast<DWORD>(jp::Read(report.beforeRestoreSeed)));
    const auto origin = relative ? &report.playerBefore : nullptr;
    if (!firstFrame && (complete || played > 0))
        WriteState(output, "initial", -1, report.playerBefore, origin);
    unsigned vehicleFrames = 0;
    for (LONG cursor = 0; cursor < played; ++cursor) {
        const auto movieFrame = firstFrame + cursor + 1;
        WriteState(output, "frame", movieFrame - 1, report.playerAfter[cursor], origin);
        WriteRetailTimer(output, movieFrame, report.playbackTimers[cursor]);
        WriteWantedStep(output, movieFrame, report.playbackWanted[cursor]);
        WriteMissionAudioStep(output, movieFrame, report.playbackMissionAudio[cursor]);
        vehicleFrames += report.playerAfter[cursor].vehicleModel != 0;
    }
    if (!complete) {
        if (played >= 0 && played < static_cast<LONG>(jp::captureLimit)) {
            const auto movieFrame = firstFrame + played + 1;
            WriteWantedStep(output, movieFrame, report.playbackWanted[played]);
            WriteMissionAudioStep(output, movieFrame, report.playbackMissionAudio[played]);
            WriteEngineAudioStep(output, movieFrame, report.playbackEngineAudio[played]);
            if (error == 11 || error == jp::clockTraceError)
                WriteRetailTimer(output, movieFrame, report.playbackTimers[played]);
        }
        return false;
    }
    if (!totalFrames)
        std::fprintf(output, "vehicle frames=%u\n", vehicleFrames);
    return !std::ferror(output);
}

void WriteSceneLighting(std::FILE* output, const jp::SceneLighting& lighting) {
    if (!lighting.valid) {
        std::fputs(" lighting=unavailable", output);
        return;
    }
    std::fprintf(output, " timeOfDay=%02u:%02u:%02u weather=%d->%d weatherBlend=%.9g wetRoads=%.9g "
                 "skyTop=%lu,%lu,%lu skyBottom=%lu,%lu,%lu extraColour=%lu/%u/%.9g "
                 "blurRgb=%lu,%lu,%lu blurType=%lu blurAmount=%lu blurAlpha=%lu",
                 lighting.hours, lighting.minutes, lighting.seconds, lighting.oldWeather, lighting.newWeather,
                 lighting.weatherBlend, lighting.wetRoads,
                 lighting.skyTop[0], lighting.skyTop[1], lighting.skyTop[2],
                 lighting.skyBottom[0], lighting.skyBottom[1], lighting.skyBottom[2],
                 lighting.extraColour, static_cast<unsigned>(lighting.extraColourOn), lighting.extraColourBlend,
                 lighting.blurRgb[0], lighting.blurRgb[1], lighting.blurRgb[2], lighting.blurType,
                 lighting.blurAmount, lighting.blurAlpha);
}

void WriteMissionScriptTrace(std::FILE* output, LONG movieFrame, const jp::MissionScriptTrace& trace) {
    if (!trace.captured)
        return;
    if (trace.dropped)
        std::fprintf(output, "mission script trace movieFrame=%ld dropped=%u\n", movieFrame, trace.dropped);
    const auto count = (std::min)(trace.count, static_cast<unsigned>(std::size(trace.ticks)));
    for (unsigned i = 0; i < count; ++i) {
        const auto& tick = trace.ticks[i];
        const auto& before = tick.before;
        const auto& after = tick.after;
        std::fprintf(output, "mission script movieFrame=%ld tick=%u name=%.8s ip=%08lx->%08lx wake=%lu->%lu "
                     "depth=%u->%u active=%u->%u condition=%u->%u locals=%016llx->%016llx "
                     "commands=%lu first=%08lx last=%08lx flow=%016llx",
                     movieFrame, i + 1, tick.name.data(), before.instruction, after.instruction,
                     before.wakeTime, after.wakeTime, static_cast<unsigned>(before.depth), static_cast<unsigned>(after.depth),
                     static_cast<unsigned>(before.active), static_cast<unsigned>(after.active),
                     static_cast<unsigned>(before.condition), static_cast<unsigned>(after.condition),
                     static_cast<unsigned long long>(before.locals), static_cast<unsigned long long>(after.locals),
                     tick.commands, tick.firstInstruction, tick.lastInstruction, static_cast<unsigned long long>(tick.flow));
        const auto recorded = (std::min)(tick.commands, static_cast<DWORD>(tick.instructionPrefix.size()));
        for (DWORD j = 0; j < recorded; ++j)
            std::fprintf(output, "%s%08lx", j ? "," : " ips=", tick.instructionPrefix[j]);
        const auto checks = (std::min)(tick.modelCheckCount, static_cast<unsigned>(tick.modelChecks.size()));
        for (unsigned j = 0; j < checks; ++j) {
            const auto& check = tick.modelChecks[j];
            std::fprintf(output, "%s%u:%u", j ? "," : " models=", static_cast<unsigned>(check.model), check.ready);
        }
        if (tick.modelCheckCount > checks)
            std::fprintf(output, " modelChecksDropped=%u", tick.modelCheckCount - checks);
        std::fputc('\n', output);
    }
}

void WriteGameplayTrace(std::FILE* output, LONG movieFrame, const jp::GameplayTrace& trace) {
    const auto writeFloats = [output](const char* name, std::span<const float> fields) {
        std::fprintf(output, " %s=", name);
        for (std::size_t i = 0; i < fields.size(); ++i)
            std::fprintf(output, "%s%08x", i ? "," : "", std::bit_cast<std::uint32_t>(fields[i]));
    };
    for (unsigned phase = 0; phase < jp::GameplayPhaseCount; ++phase) {
        if (!(trace.captured & (1U << phase)))
            continue;
        const auto& state = trace.states[phase];
        std::fprintf(output, "gameplay phase movieFrame=%ld phase=%s hash=%016llx timer=%lu gameMs=%lu "
                     "population=%ld vehicle=%lu", movieFrame, jp::gameplayPhaseNames[phase],
                     static_cast<unsigned long long>(jp::GameplayDigest(state)), state.timerFrame, state.gameMs,
                     state.populationBranch, state.vehicleModel);
        writeFloats("playerMatrix", state.matrix);
        if (state.vehicleModel) {
            writeFloats("vehicleMatrix", state.vehicleMatrix);
            writeFloats("vehicleVelocity", state.vehicleVelocity);
            writeFloats("vehicleHealth", std::span(&state.vehicleHealth, 1));
        }
        const auto& car = state.automobile;
        if (car.valid) {
            writeFloats("carControls", car.controls);
            writeFloats("suspension", car.suspension);
            writeFloats("wheelContact", car.wheelContact);
            std::fprintf(output, " padMode=%u controlMask=%04x steeringHistoryIndex=%lu steeringHistory=",
                         static_cast<unsigned>(car.padMode), static_cast<unsigned>(car.controlMask), car.steeringHistoryIndex);
            for (std::size_t i = 0; i < car.steeringHistory.size(); ++i)
                std::fprintf(output, "%s%d", i ? "," : "", car.steeringHistory[i]);
        }
        WriteSceneLighting(output, state.lighting);
        std::fputc('\n', output);
    }
    WriteMissionScriptTrace(output, movieFrame, trace.scripts);
    const auto& physics = trace.physics;
    if (!physics.captured)
        return;
    std::fprintf(output, "physics trace movieFrame=%ld calls=%u dropped=%u\n", movieFrame, physics.count, physics.dropped);
    const auto writeBits = [output](const char* name, std::span<const DWORD> words) {
        std::fprintf(output, " %s=", name);
        for (std::size_t i = 0; i < words.size(); ++i)
            std::fprintf(output, "%s%08lx", i ? "," : "", words[i]);
    };
    const auto count = (std::min)(physics.count, static_cast<unsigned>(std::size(physics.calls)));
    for (unsigned i = 0; i < count; ++i) {
        const auto& event = physics.calls[i];
        const auto writeState = [&](const char* side, const jp::AutomobilePhysicsState& state) {
            std::fprintf(output, "physics call movieFrame=%ld call=%u phase=%s return=%08lx side=%s step=%08lx gearAudio=%u flags=",
                         movieFrame, i + 1, jp::automobilePhysicsPhaseNames[static_cast<unsigned>(event.phase)],
                         event.returnAddress, side, state.timeStep, static_cast<unsigned>(state.engineGearChange));
            for (const auto flag : state.entityFlags)
                std::fprintf(output, "%02x", static_cast<unsigned>(flag));
            writeBits("matrix", state.matrix);
            writeBits("velocity", state.velocity);
            writeBits("suspension", state.suspension);
            writeBits("previousSuspension", state.previousSuspension);
            writeBits("wheelContact", state.contact);
            std::fputc('\n', output);
        };
        writeState("before", event.before);
        writeState("after", event.after);
    }
}

void WriteWantedStep(std::FILE* output, LONG movieFrame, const jp::WantedStep& step) {
    if (!step.captured)
        return;
    std::fprintf(output, "wanted trace movieFrame=%ld entry=%ld/%ld beforeWorld=%ld/%ld afterIdle=%ld/%ld "
                 "updateHooks=%x crimeHooks=%x changes=%u dropped=%u\n",
                 movieFrame, step.entry.level, step.entry.chaos, step.beforeWorld.level, step.beforeWorld.chaos,
                 step.afterIdle.level, step.afterIdle.chaos, step.updateHooks, step.crimeHooks, step.count, step.dropped);
    const auto count = (std::min)(step.count, static_cast<unsigned>(std::size(step.changes)));
    for (unsigned i = 0; i < count; ++i) {
        const auto& change = step.changes[i];
        std::fprintf(output, "wanted change movieFrame=%ld site=%08lx gameMs=%lu level=%ld->%ld chaos=%ld->%ld "
                     "phase=%s", movieFrame, change.site, change.gameMs, change.before.level, change.after.level,
                     change.before.chaos, change.after.chaos, change.reachedWorld ? "world-or-later" : "before-world");
        if (change.crimeSite)
            std::fprintf(output, " crimeSite=%08lx crimeType=%ld", change.crimeSite, change.crimeType);
        std::fputc('\n', output);
    }
}

void WriteMissionAudioStep(std::FILE* output, LONG movieFrame, const jp::MissionAudioStep& step) {
    constexpr const char* actions[]{"load", "loaded", "play", "finished", "clear"};
    const auto count = (std::min)(step.count, static_cast<unsigned>(std::size(step.events)));
    if (step.dropped)
        std::fprintf(output, "mission audio movieFrame=%ld dropped=%u\n", movieFrame, step.dropped);
    if (step.mismatch != jp::MissionAudioMismatch::None)
        std::fprintf(output, "mission audio mismatch movieFrame=%ld call=%u reason=%s\n",
                     movieFrame, step.mismatchCall,
                     step.mismatch == jp::MissionAudioMismatch::NotReady ? "asset-not-ready" : "call-sequence");
    for (unsigned i = 0; i < count; ++i) {
        const auto& event = step.events[i];
        const auto index = static_cast<unsigned>(event.action);
        if (index >= std::size(actions))
            continue;
        std::fprintf(output, "mission audio movieFrame=%ld action=%s slot=%lu gameMs=%lu wallMs=%llu",
                     movieFrame, actions[index], event.slot + 1, event.gameMs,
                     static_cast<unsigned long long>(event.wallMs));
        if (event.action == jp::MissionAudioAction::Load)
            std::fprintf(output, " clip=%s", event.clip.data());
        if (event.action == jp::MissionAudioAction::Loaded || event.action == jp::MissionAudioAction::Finished) {
            std::fprintf(output, " result=%u", static_cast<unsigned>(event.result));
            if (event.liveResult != event.result)
                std::fprintf(output, " liveResult=%u", static_cast<unsigned>(event.liveResult));
        }
        if (event.clock.finishAfter)
            std::fprintf(output, " clipFrames=%lu/%lu", event.clock.elapsed, event.clock.finishAfter);
        std::fputc('\n', output);
    }
}

void WriteEngineAudioStep(std::FILE* output, LONG movieFrame, const jp::EngineAudioStep& step) {
    if (!step.captured && !step.mismatchCall)
        return;
    if (step.mismatchCall || step.dropped)
        std::fprintf(output, "engine audio trace movieFrame=%ld mismatchCall=%u dropped=%u\n",
                     movieFrame, step.mismatchCall, step.dropped);
    const auto count = (std::min)(step.count, static_cast<unsigned>(std::size(step.queries)));
    for (unsigned i = 0; i < count; ++i) {
        const auto& query = step.queries[i];
        std::fprintf(output, "engine audio movieFrame=%ld call=%u channel=%lu result=%u liveResult=%u\n",
                     movieFrame, i + 1, query.channel, static_cast<unsigned>(query.result),
                     static_cast<unsigned>(query.liveResult));
    }
}

namespace {
constexpr DWORD freshWaitMs = 180'000;

struct OpeningState {
    unsigned long long gameplay, pedestrians, traffic, contacts;
    DWORD rng;

    bool Matches(const jp::PlayerState& state) const {
        const auto& world = state.afterIdle;
        return gameplay == jp::GameplayDigest(state) && world.rngValid && rng == world.rngSeed &&
            world.pedestrians.valid && pedestrians == world.pedestrians.hash &&
            traffic == world.trafficHash && contacts == world.contactHash;
    }
};

struct OpeningClockInput {
    DWORD startFrame, startMs;
    std::vector<jp::RetailClockFrame> frames;
    std::vector<OpeningState> states;
};

template<class Number>
bool ReadStateHex(std::string_view row, std::string_view tag, Number& value) {
    const auto field = row.find(tag);
    if (field == std::string_view::npos)
        return false;
    row.remove_prefix(field + tag.size());
    const auto token = row.substr(0, row.find(' '));
    const auto parsed = std::from_chars(token.data(), token.data() + token.size(), value, 16);
    return parsed.ec == std::errc{} && parsed.ptr == token.data() + token.size();
}

bool ReadOpeningClock(const std::filesystem::path& path, OpeningClockInput& clock, std::size_t count, bool verifyPrefix) {
    std::error_code error;
    if (std::filesystem::file_size(path, error) > 8 * 1024 * 1024 || error)
        return false;
    std::ifstream file(path);
    const auto size = std::to_string(count);
    const auto summary = "playback frames=" + size + " verified=" + size + " expected=" + size + " error=0";
    bool readStart = false, complete = false;
    std::string line;
    while (std::getline(file, line)) {
        if (line.starts_with("opening first input ")) {
            if (readStart || sscanf_s(line.c_str(), "opening first input timer=%lu gameMs=%lu", &clock.startFrame, &clock.startMs) != 2)
                return false;
            readStart = true;
        } else if (line.starts_with("playback frames=")) {
            if (!readStart || complete || line != summary)
                return false;
            complete = true;
        } else if (verifyPrefix && (line.starts_with("initial ") || line.starts_with("frame "))) {
            LONG index;
            OpeningState state{};
            const auto expected = static_cast<LONG>(clock.states.size()) - 1;
            if (!complete || expected >= static_cast<LONG>(count) ||
                !line.starts_with(expected < 0 ? "initial " : "frame ") ||
                sscanf_s(line.c_str(), "%*s %ld %llx", &index, &state.gameplay) != 2 || index != expected ||
                !ReadStateHex(line, " rngPost=", state.rng) || !ReadStateHex(line, " pedsPost=", state.pedestrians) ||
                !ReadStateHex(line, " trafficPost=", state.traffic) || !ReadStateHex(line, " contactsPost=", state.contacts))
                return false;
            clock.states.push_back(state);
        } else if (line.starts_with("timer trace ")) {
            if (!complete || clock.frames.size() == count)
                return false;
            jp::RetailClockFrame frame{};
            if (!ReadRetailClockFrame(file, line, static_cast<DWORD>(clock.frames.size()) + 1, frame))
                return false;
            clock.frames.push_back(frame);
        }
    }
    return !file.bad() && complete && clock.frames.size() == count && (!verifyPrefix || clock.states.size() == count + 1);
}

void ArmFreshPlayback(jp::Report& report, std::span<const jp::InputSample> trace, HWND fixedWindow,
                      bool opening = false, const OpeningClockInput& clock = {}, bool park = false) {
    PreparePlayback(report, trace, -1);
    report.startup = {};
    report.startup.fixedMenuWindow = fixedWindow;
    report.startup.opening.enabled = opening;
    report.startup.opening.parkAfterPlayback = park;
    if (!clock.frames.empty()) {
        report.startup.opening.replayClock = true;
        report.startup.opening.clockStartFrame = clock.startFrame;
        report.startup.opening.clockStartMs = clock.startMs;
        std::ranges::copy(std::span(clock.frames).first(trace.size()), report.clockTrace);
        report.clockTraceFrames = static_cast<LONG>(trace.size());
    }
    InterlockedExchange(&report.commandDeadline, static_cast<LONG>(GetTickCount() + freshWaitMs));
    InterlockedExchange(&report.command, jp::FreshArmed);
}

void WriteStartup(jp::Report& report) {
    const auto& startup = report.startup;
    if (report.attachSeedValid)
        std::printf("fresh attached rng=%08lx\n", report.attachSeed);
    if (jp::Read(report.startup.sawFrontend)) {
        std::printf("fresh frontend timer=%lu gameMs=%lu rng=", startup.menuFrame, startup.menuMs);
        if (startup.menuSeedValid)
            std::printf("%08lx\n", startup.menuSeed);
        else
            std::puts("unavailable");
    }
    const auto started = jp::Read(report.startup.started);
    std::printf("fresh startup started=%ld frontendCalls=%ld worldCalls=%ld cutsceneIdles=%ld disabledIdles=%ld\n",
                started, startup.frontendCalls, startup.worldCalls,
                startup.cutsceneIdles, startup.disabledIdles);
    const auto& opening = startup.opening;
    if (opening.enabled) {
        std::printf("opening load returned=%u timer=%lu gameMs=%lu hooks=%x earlierIdles=%ld\n",
                    static_cast<unsigned>(opening.loaded), opening.loadFrame, opening.loadMs,
                    opening.hookMask, opening.earlierIdles);
        if (opening.replayClock)
            std::printf("opening clock trace frames=%ld expectedStart=%lu/%lu observedStart=%lu/%lu\n",
                        report.clockTraceFrames, opening.clockStartFrame, opening.clockStartMs,
                        opening.startFrame, opening.startMs);
        if (started)
            std::printf("opening first input timer=%lu gameMs=%lu cutscene=%u player=%u stage=%lu controlMask=%04x "
                        "firstPresent=%ld firstSkipCheck=%ld acceptedSkip=%ld\n",
                        opening.startFrame, opening.startMs, static_cast<unsigned>(opening.startsInCutscene),
                        static_cast<unsigned>(opening.startsWithPlayer), opening.startStage,
                        static_cast<unsigned>(opening.startControlMask), opening.firstPresent,
                        opening.firstSkipCheck, opening.acceptedSkip);
        const auto& failure = opening.failure;
        if (failure.update) {
            std::printf("opening update rejected frame=%ld world=%u clock=%u pad=%u keys=%u input=%u "
                        "inputMask=%02x timer=%u player=%s userPause=%u codePause=%u menu=%u cutsceneWorld=%u controlMask=%04x\n",
                        failure.update, failure.worldCalls, failure.clockSamples, static_cast<unsigned>(failure.padApplied),
                        static_cast<unsigned>(failure.keysApplied), static_cast<unsigned>(failure.inputMatched),
                        failure.inputChannels, static_cast<unsigned>(failure.timerMatched),
                        failure.playerSampleAttempted ? "unavailable" : "unattempted",
                        static_cast<unsigned>(failure.userPause), static_cast<unsigned>(failure.codePause),
                        static_cast<unsigned>(failure.menuActive), static_cast<unsigned>(failure.cutsceneWorld),
                        static_cast<unsigned>(failure.controlMask));
            if (failure.inputChannels & 3) {
                const auto& input = report.inputs[failure.update - 1].input;
                std::printf("opening rejected Enter expected=%02x/%02x observed=%02x/%02x\n",
                            static_cast<unsigned>(input.keyboardOld[jp::keyboardEnter]),
                            static_cast<unsigned>(input.keyboardNew[jp::keyboardEnter]),
                            static_cast<unsigned>(failure.observedEnterOld), static_cast<unsigned>(failure.observedEnterNew));
            }
        }
    }
    if (startup.fixedMenuWindow) {
        std::printf("fresh fixed menu updates=%ld selections=%ld\n", startup.menuUpdates, startup.menuSelections);
        std::printf("fresh menu clock origin=%lu last=%lu samples=%ld extra=%ld extraSiteMask=%08lx\n",
                    startup.menuClockOrigin, startup.menuClockLast, startup.menuClockSamples,
                    startup.menuExtraClockSamples, startup.menuClockHooks);
        for (const auto& attempt : startup.menuAttempts) {
            if (attempt.update) {
                const bool confirm = attempt.update == jp::startGameMenuUpdate || attempt.update == jp::newGameMenuUpdate;
                std::printf("fresh menu selection update=%ld key=%s page=%ld entry=%ld fade=%ld gameNotLoaded=%s navigation=%s applied=%s\n",
                            attempt.update, confirm ? "enter" : "up", attempt.page, attempt.entry, attempt.fade,
                            attempt.gameNotLoaded ? "yes" : "no", attempt.navigationAllowed ? "yes" : "no",
                            attempt.applied ? "yes" : "no");
            }
        }
    }
    if (!started)
        return;
    if (startup.rngTracing) {
        std::printf("fresh rng draws=%lu reseeds=%lu unlisted=%lu chain=%s\n", startup.rngDraws,
                    startup.rngSeeds, startup.rngUnlisted, startup.rngChainMatched ? "matched" : "differed");
        for (unsigned i = 0; i < startup.rngCallerCount; ++i) {
            const auto& caller = startup.rngCallers[i];
            std::printf("fresh rng caller return=%08lx draws=%lu reseeds=%lu", caller.address, caller.draws, caller.seeds);
            if (caller.seeds)
                std::printf(" lastSeedArgument=%08lx", caller.lastSeedArgument);
            std::putchar('\n');
        }
    } else {
        std::puts("fresh rng chain=unavailable");
    }
    const auto events = jp::Read(report.startup.timerEventCount);
    std::printf("fresh timer captureFrames=%ld extraSiteMask=%08lx events=%ld dropped=%ld\n",
                jp::startupTimerFrames, startup.timerHookMask, events, jp::Read(report.startup.timerEventsDropped));
    for (LONG i = 0; i < events; ++i) {
        const auto& event = startup.timerEvents[i];
        std::printf("fresh timer frame=%ld site=%08lx clock=%s timer=%lu->%lu gameMs=%lu->%lu\n",
                    event.frame, event.site, event.virtualClock ? "virtual" : "retail",
                    event.timerBefore, event.timerAfter, event.msBefore, event.msAfter);
    }
}

bool PlayTrace(jp::Report& report, std::span<const jp::InputSample> trace, LONG restoreMs,
               bool fresh, bool fixedMenu, HWND window) {
    if (fresh && !fixedMenu && jp::Read(report.worldCalls)) {
        std::fputs("The game has already run a world update. Start the fresh test from the title menu.\n", stderr);
        return false;
    }
    if ((!fixedMenu && jp::Read(report.command) != jp::Run) || jp::Read(report.captureState) != jp::CaptureIdle ||
        jp::Read(report.playbackError) == 3)
        return false;
    const bool align = restoreMs >= 0;
    const DWORD playbackBudget = jp::PlaybackBudget(static_cast<DWORD>(trace.size()));
    constexpr DWORD restoreWaitMs = 60'000;
    if (fresh) {
        if (!fixedMenu) {
            ArmFreshPlayback(report, trace, nullptr);
            std::puts("Fresh test ready. Start a new game from the title menu.");
            std::fflush(stdout);
        }
    } else {
        PreparePlayback(report, trace, restoreMs);
        InterlockedExchange(&report.commandDeadline,
                            static_cast<LONG>(GetTickCount() + (align ? restoreWaitMs : playbackBudget)));
        InterlockedExchange(&report.command, align ? jp::PlaybackArmed : jp::Playback);
    }
    if (align) {
        if (!Wait([&] { return jp::Read(report.armed) != 0 || jp::Read(report.playbackError) != 0; }, 1500) ||
            jp::Read(report.playbackError)) {
            InterlockedExchange(&report.command, jp::Run);
            std::fputs("Active gameplay did not acknowledge the restore trigger.\n", stderr);
            return false;
        }
        std::printf("armed gameMs=%ld. Load the scratch slot now.\n", restoreMs);
        std::fflush(stdout);
    }
    bool ready = !align && !fresh;
    if (fresh || align) {
        bool announced = false;
        ready = Wait([&] {
            if (!IsWindow(window) || jp::Read(report.playbackError))
                return true;
            if (fixedMenu && !announced && jp::Read(report.startup.sawFrontend) &&
                report.startup.menuFrame == 0 && report.startup.menuSeedValid &&
                report.startup.menuSeed == jp::fixedMenuInitialSeed) {
                announced = true;
                std::puts("Fresh test ready. New Game will start automatically.");
                std::fflush(stdout);
            }
            return jp::Read(fresh ? report.startup.started : report.restored) != 0;
        },
                     (fresh ? freshWaitMs : restoreWaitMs) + 500) && IsWindow(window);
    }
    const bool finished = ready && Wait([&] { return !IsWindow(window) || jp::Read(report.playbackDone) ||
                                                    jp::Read(report.playbackError); }, playbackBudget + 500) && IsWindow(window);
    const auto priorCommand = jp::Read(report.command);
    const bool parked = report.startup.opening.parkAfterPlayback && finished &&
        !jp::Read(report.playbackError) && jp::Read(report.playbackDone) && priorCommand == jp::Freeze;
    if (parked)
        InterlockedExchange(&report.commandDeadline, static_cast<LONG>(GetTickCount() + 30'000));
    else
        InterlockedExchange(&report.command, jp::Run);
    if (fresh)
        InterlockedCompareExchange(&report.rngTraceActive, jp::RngTraceOff, jp::RngTraceFresh);
    if (!finished)
        InterlockedCompareExchange(&report.playbackError,
            !ready && priorCommand != jp::Playback ? (fresh ? 7 : 5) : 3, 0);
    const auto error = jp::Read(report.playbackError);
    if (error == 5)
        std::fputs("No matching restore was observed before the deadline. Arm playback again.\n", stderr);
    if (error == 6)
        std::fputs("The JP gameplay clock call is unavailable for playback.\n", stderr);
    if (error == 7)
        std::fputs("No fresh frontend-to-gameplay transition was observed. Start a new JP process and retry.\n", stderr);
    if (error == 8)
        std::fputs("The fixed menu sequence did not reach the expected New Game state. See the fresh log.\n", stderr);
    if (error == 9)
        std::fputs("Vice City lost focus during the fixed menu sequence. Start a new JP process and retry.\n", stderr);
    if (error == 10)
        std::fputs("The first observed JP frontend did not have timer frame 0 and seed 237c228a. No menu keys were sent.\n", stderr);
    if (error == 11)
        std::fputs("The JP frontend pause clock changed outside the observed timer calls. See the fresh log.\n", stderr);
    if (error == jp::openingHooksError)
        std::fputs("The JP loading, presentation or cutscene observer did not match. No opening replay was started.\n", stderr);
    if (error == jp::openingClockBoundaryError)
        std::fputs("The JP opening timer did not match the recorded clock's starting boundary. No opening input was sent.\n", stderr);
    if (fresh)
        WriteStartup(report);
    const bool passed = WritePlayback(stdout, report, align, fresh) && std::fflush(stdout) == 0;
    if (fresh) {
        report.startup.opening.enabled = false;
        MessageBeep(passed ? MB_OK : MB_ICONEXCLAMATION);
    }
    return passed;
}

bool VerifyOpeningRetake(const jp::Report& report, const OpeningClockInput& reference, std::size_t prefix) {
    const auto& opening = report.startup.opening;
    if (opening.earlierIdles || (prefix && opening.firstPresent != 1)) {
        std::fputs("Opening handoff missed the first gameplay boundary.\n", stderr);
        return false;
    }
    for (std::size_t i = 0; i <= prefix; ++i) {
        const auto& state = i ? report.playerAfter[i - 1] : report.playerBefore;
        if (!reference.states[i].Matches(state)) {
            std::fprintf(stderr, "Opening reference differed at frame %zu. Authoring did not start.\n", i);
            return false;
        }
    }
    std::printf("Opening retake ready at frame %zu. Verified initial state and %zu updates.\n", prefix, prefix);
    std::fflush(stdout);
    return true;
}
}

int wmain(int argc, wchar_t** argv) {
    const bool virtualClock = argc == 4 && std::wcscmp(argv[3], L"clock") == 0;
    const bool input = argc == 4 && std::wcscmp(argv[3], L"input") == 0;
    const bool opening = argc >= 5 && argc <= 7 && std::wcscmp(argv[3], L"fresh-opening-wait") == 0;
    const bool waitForWindow = opening || (argc == 5 && std::wcscmp(argv[3], L"fresh-fixed-wait") == 0);
    const bool fixedMenu = waitForWindow || (argc == 5 && std::wcscmp(argv[3], L"fresh-fixed") == 0);
    const bool fresh = fixedMenu || (argc == 5 && std::wcscmp(argv[3], L"fresh") == 0);
    const bool playback = fresh || ((argc == 5 || argc == 6) && std::wcscmp(argv[3], L"play") == 0);
    const bool control = argc >= 5 && argc <= 7 && std::wcscmp(argv[3], L"control") == 0;
    const bool restoreCheckpointRng = control && argc >= 6 && std::wcscmp(argv[5], L"checkpoint-rng") == 0;
    const int afterRng = restoreCheckpointRng ? 6 : 5;
    const bool preciseMouse = control && argc > afterRng && std::wcscmp(argv[afterRng], L"precise-mouse") == 0;
    const int driveIndex = afterRng + preciseMouse;
    if (control && (argc > driveIndex + 1 || (preciseMouse && argc != driveIndex))) {
        std::fputs("Expected at most one driving trace after the control options.\n", stderr);
        return 2;
    }
    if (!playback && !control && (argc != 4 || (!virtualClock && !input && std::wcscmp(argv[3], L"observe") &&
                                   std::wcscmp(argv[3], L"prove")))) {
        std::fputs("Usage: tas-probe.exe pid path-to-probe-dll observe|prove|clock|input|play trace.tsv [restore-game-ms]|fresh trace.tsv|fresh-fixed trace.tsv|control savestate.log [checkpoint-rng] [drive.tsv|precise-mouse]\n"
                   "Early attachment: tas-probe.exe game-exe path-to-probe-dll fresh-fixed-wait|fresh-opening-wait trace.tsv [opening-clock.log [retake-frame]]\n",
                   stderr);
        return 2;
    }
    std::vector<jp::InputSample> trace;
    if (control && argc > driveIndex && (!ReadTrace(argv[driveIndex], trace) || trace.size() != jp::captureLimit)) {
        std::fputs("Expected a contiguous 1000-frame gameplay driving trace.\n", stderr);
        return 2;
    }
    if (playback && !ReadTrace(argv[4], trace)) {
        std::fputs("Expected a contiguous, unpaused gameplay input trace.\n", stderr);
        return 2;
    }
    OpeningClockInput openingClock{};
    const bool openingRetake = opening && argc == 7;
    auto playCount = trace.size();
    if (openingRetake) {
        wchar_t* end;
        errno = 0;
        playCount = std::wcstoul(argv[6], &end, 10);
        if (errno || end == argv[6] || *end || *argv[6] == L'-' || playCount > trace.size()) {
            std::fputs("The opening retake frame must be within the input trace.\n", stderr);
            return 2;
        }
    }
    if (opening && argc >= 6 && !ReadOpeningClock(argv[5], openingClock, trace.size(), openingRetake)) {
        std::fputs("The opening clock log requires a verified playback and complete ordered timer samples for the input trace.\n", stderr);
        return 2;
    }
    LONG restoreMs = -1;
    if (playback && argc == 6 && !opening) {
        wchar_t* restoreEnd;
        errno = 0;
        restoreMs = std::wcstol(argv[5], &restoreEnd, 10);
        if (errno || restoreEnd == argv[5] || *restoreEnd || restoreMs < 0)
            return 2;
    }
    WindowSearch search{};
    std::unique_ptr<std::remove_pointer_t<HMODULE>, decltype(&FreeLibrary)> dll(nullptr, FreeLibrary);
    FARPROC proc = nullptr;
    if (waitForWindow) {
        dll.reset(LoadLibraryW(argv[2]));
        proc = dll ? GetProcAddress(dll.get(), "_ProbeMessage@12") : nullptr;
        if (!proc) {
            std::fprintf(stderr, "Could not preload the JP message hook (Windows error %lu).\n", GetLastError());
            return 2;
        }
        search.imagePath = argv[1];
        std::puts("Fixed menu waiting for the JP game window.");
        std::fflush(stdout);
        const auto timeout = GetTickCount64() + 30'000;
        do {
            EnumWindows(FindGameWindow, reinterpret_cast<LPARAM>(&search));
            if (search.thread)
                break;
            Sleep(1);
        } while (GetTickCount64() < timeout);
    } else {
        wchar_t* end;
        search.pid = std::wcstoul(argv[1], &end, 10);
        if (!search.pid || *end)
            return 2;
        EnumWindows(FindGameWindow, reinterpret_cast<LPARAM>(&search));
    }
    if (!search.thread) {
        std::fputs(waitForWindow ? "No GTA: Vice City window appeared for the selected executable.\n" :
                                  "No visible GTA: Vice City window for that process.\n", stderr);
        return 2;
    }
    wchar_t name[64];
    jp::MappingName(name, search.pid);
    wchar_t controllerName[80];
    swprintf_s(controllerName, L"%ls-controller", name);
    HANDLE controller = CreateMutexW(nullptr, FALSE, controllerName);
    if (!controller || GetLastError() == ERROR_ALREADY_EXISTS) {
        if (controller)
            CloseHandle(controller);
        std::fputs("A controller is already running or could not be created.\n", stderr);
        return 2;
    }
    HANDLE mapping = CreateFileMappingW(INVALID_HANDLE_VALUE, nullptr, PAGE_READWRITE, 0,
                                        sizeof(jp::Report), name);
    const bool existing = GetLastError() == ERROR_ALREADY_EXISTS;
    if (!mapping) {
        CloseHandle(controller);
        return 2;
    }
    if (existing && fixedMenu) {
        std::fputs("The fixed menu test must attach to a new JP process.\n", stderr);
        CloseHandle(mapping);
        CloseHandle(controller);
        return 2;
    }
    auto report = static_cast<jp::Report*>(
        MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(jp::Report)));
    if (fixedMenu && report)
        ArmFreshPlayback(*report, std::span(trace).first(playCount), search.window, opening, openingClock, openingRetake);
    DWORD loadError = 0;
    if (!existing && !dll) {
        dll.reset(LoadLibraryW(argv[2]));
        loadError = dll ? 0 : GetLastError();
        proc = dll ? GetProcAddress(dll.get(), "_ProbeMessage@12") : nullptr;
    }
    HHOOK hook = proc && report
        ? SetWindowsHookExW(WH_GETMESSAGE, reinterpret_cast<HOOKPROC>(proc), dll.get(), search.thread)
        : nullptr;
    const DWORD hookError = proc && report && !hook ? GetLastError() : 0;
    int result = 2;
    if (report && (existing || (hook && Wait([&] {
            PostMessageW(search.window, WM_NULL, 0, 0);
            const auto status = jp::Read(report->status);
            return status == 1 || (!waitForWindow && status < 0) || !IsWindow(search.window);
        }, waitForWindow ? 5000 : 2000))) && jp::Read(report->status) == 1) {
        if (input) {
            result = RecordInput(*report) ? 0 : 1;
        } else if (playback) {
            const bool played = PlayTrace(*report, std::span(trace).first(playCount), restoreMs, fresh, fixedMenu, search.window);
            result = played ? 0 : 1;
            if (openingRetake) {
                if (played && jp::Read(report->command) == jp::Freeze && VerifyOpeningRetake(*report, openingClock, playCount)) {
                    const auto provider = std::filesystem::path(argv[4]).parent_path() / L"savestate.log";
                    result = ControlGame(*report, search.window, provider.c_str(), true, {}, false, true) ? 0 : 1;
                } else {
                    result = 1;
                }
                report->startup.opening.parkAfterPlayback = false;
                InterlockedExchange(&report->command, jp::Run);
            }
        } else if (control) {
            result = ControlGame(*report, search.window, argv[4], restoreCheckpointRng, trace, preciseMouse) ? 0 : 1;
        } else if (virtualClock || std::wcscmp(argv[3], L"prove") == 0) {
            Print("attached", *report);
            const bool proofPassed = Prove(*report, search.window, virtualClock);
            const auto world = jp::Read(report->worldCalls);
            InterlockedExchange(&report->command, jp::Run);
            result = proofPassed && Wait([&] { return jp::Read(report->worldCalls) > world; }, 1000)
                ? 0 : 1;
        } else {
            Print("attached", *report);
            Sleep(1500);
            result = jp::Read(report->completed) || jp::Read(report->frontendCalls) ? 0 : 1;
        }
        if (!input && !playback && !control) {
            Sleep(150);
            Print("running", *report);
        }
    } else if (!report) {
        std::fputs("Could not map the probe report.\n", stderr);
    } else if (loadError) {
        std::fprintf(stderr, "Could not load the probe DLL (Windows error %lu).\n", loadError);
    } else if (!existing && !proc) {
        std::fputs("The probe DLL is missing its message hook export.\n", stderr);
    } else if (hookError) {
        std::fprintf(stderr, "Could not attach to the game window thread (Windows error %lu).\n", hookError);
    } else if (jp::Read(report->status) == -1) {
        std::fprintf(stderr, "JP validation failed at %08lx (observed %08lx).\n",
                     report->attachAddress, report->attachObserved);
    } else {
        std::fputs("The game window did not acknowledge the probe hook.\n", stderr);
    }
    if (hook)
        UnhookWindowsHookEx(hook);
    if (report)
        UnmapViewOfFile(report);
    CloseHandle(mapping);
    CloseHandle(controller);
    return result;
}
