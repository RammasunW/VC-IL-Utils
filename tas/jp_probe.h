#pragma once

#include <windows.h>
#include <array>
#include <bit>
#include <cwchar>
#include <string_view>
#include "jp_input.h"
#include "jp_telemetry.h"

namespace jp {
struct CallSite { DWORD address, target; };
constexpr DWORD imageBase = 0x400000;
constexpr DWORD timestamp = 0x40758BC6;
constexpr DWORD frameCounter = 0xA0A8A8;
constexpr DWORD gameClock = 0x971B34;
constexpr DWORD pauseClock = 0x68E3A4;
constexpr DWORD userPause = 0xA0DB46;
constexpr DWORD codePause = 0xA0DB87;
constexpr DWORD timeScale = 0x97C26C;
constexpr DWORD timeStep = 0x97242C;
constexpr DWORD timerTicksPerMs = 0x68E3A0;
constexpr DWORD previousCounter = 0x702300;
constexpr DWORD timerCounterCall = 0x4D08B1;
constexpr DWORD counterImport = 0x6EF474;
constexpr DWORD keyboardOld = 0x7DAB90;
constexpr DWORD keyboardNew = 0x7CE5B0;
constexpr DWORD mouseOld = 0x933910;
constexpr DWORD mouseNew = 0x94A790;
constexpr DWORD controllerOld = 0x7D8CE2;
constexpr DWORD controllerNew = 0x7D8CB8;
constexpr DWORD padGetWeapon = 0x4AA150;
constexpr DWORD playerControlsDisabled = controllerNew + 0xF0;
constexpr DWORD menuManager = 0x866638;
constexpr DWORD menuEntry = menuManager + 0x30;
constexpr DWORD menuActive = menuManager + 0x38;
constexpr DWORD menuAllowNavigation = menuManager + 0x36;
constexpr DWORD menuGameNotLoaded = menuManager + 0x6C;
constexpr DWORD menuPage = menuManager + 0xF8;
constexpr DWORD menuFade = menuManager + 0x108;
constexpr DWORD platformGameState = 0x9B2F18, platformPlayingGame = 13;
constexpr unsigned keyboardEnter = 0x25A;
constexpr unsigned keyboardUp = 0x226;
constexpr DWORD cutsceneWorld = 0xA0DB58;
constexpr DWORD cutsceneRunning = 0xA0DAC2;
constexpr DWORD cutsceneLoadStage = 0xA0D69C;
constexpr DWORD retailReplayMode = 0xA0DB06;
constexpr BYTE retailPlaybackMode = 1;
constexpr CallSite playerLookup{0x4A5B13, 0x4BBA40};
constexpr DWORD rngTlsIndex = 0x6DBB18;
constexpr DWORD rngTlsLookup = 0x668560;
constexpr DWORD rngDrawEntry = 0x648A20;
constexpr DWORD rngSeedEntry = 0x648A60;
constexpr unsigned rngSeedOffset = 8;
// Diagnostic: reseed the thread's CRT rand state at the start of every world
// update. Draws inside an update still advance normally, so distribution is
// preserved and no rejection loop can spin, but every update starts from the
// same seed and therefore depends only on the frame, not on history.
constexpr DWORD constantRngSeed = 42;
// Words that are simultaneously a plausible game float and a graphics-object
// address: the provider's broad remap rewrites them, which turns a coordinate
// into a pointer (spiky geometry, stretched limbs). The snapshot value is the
// correct float, so it is restored whenever the live word looks pointer-shaped.
constexpr unsigned floatWordLimit = 4096;
struct FloatWordRestore {
    unsigned count;
    DWORD address[floatWordLimit];
    DWORD value[floatWordLimit];
};

// Live CPool discovery. Pool pointers are not reliably reachable from the saved
// globals image, so the probe scans the live data/bss range for CPool-shaped
// records instead of trusting hard-coded addresses.
constexpr unsigned poolDumpLimit = 24;
struct PoolDumpEntry {
    DWORD global, pool, entries, flags, size;
};

// Per-frame script command log. The script VM runs many commands inside one
// frame, so a single sample of the instruction pointer always shows the last one
// and a WAIT 0 polling loop looks frozen. Recording every executed command makes
// skip branches (IS_BUTTON_PRESSED / GOTO) visible.
constexpr unsigned scriptCommandLists = 4, scriptCommandInstructions = 48;
struct ScriptCommandList {
    DWORD script;
    unsigned count, dropped;
    char name[24];
    DWORD instruction[scriptCommandInstructions];
    WORD opcode[scriptCommandInstructions];
};
constexpr DWORD rngMultiplier = 0x41C64E6D;
constexpr DWORD rngIncrement = 0x3039;
constexpr DWORD vehiclePoolPointer = 0xA0CDF4;
constexpr unsigned vehicleStride = 0x5DC;
constexpr DWORD keptVehicles = 0x7E6D88, keptVehicleTimes = 0x948930;
constexpr DWORD modelInfoTable = 0x92A4D0;
constexpr DWORD scriptSpace = 0x81E288, mainScriptSize = 0x370E8, scriptSpaceSize = 0x3F960;
constexpr DWORD pathConnections = 0x9EE7EC;
constexpr unsigned pathConnectionCount = 20400;
using PathConnections = std::array<WORD, pathConnectionCount>;
constexpr DWORD pathNodeTable = 0x9B3E6C;
constexpr unsigned pathNodeCount = 9650, pathNodeStride = 20, pathNodeFirstLinkOffset = 12;
using PathNodeFirstLinks = std::array<WORD, pathNodeCount>;
constexpr DWORD streamingInfoBase = 0x94ADD8;
constexpr unsigned streamingInfoStride = 0x14, streamingInfoCount = 0x1F0F, streamingInfoStateOffset = 8;
using StreamingInfoStates = std::array<DWORD, streamingInfoCount>;
constexpr DWORD onMissionOffset = 0x975750, activeScriptHead = 0x972340, scriptArray = 0x7DCC48;
constexpr unsigned scriptStride = 0x88, scriptPoolSize = 128;
constexpr DWORD pedestrianPoolPointer = 0x97C2B4;
constexpr unsigned pedestrianStride = 0x6D8;
constexpr int pedestrianPoolSize = 140;
constexpr DWORD sectorNodePoolPointer = 0xA0CD48, sectorEntryPoolPointer = 0xA0A8CC;
constexpr int sectorNodePoolSize = 50000, sectorEntryPoolSize = 3200;

// cHandlingDataMgr::HandlingData[] transmission blocks. The provider's broad graphics
// remap rewrites any 32-bit word whose bits equal an old graphics object address, and
// these static floats (gear shift velocities, max velocities, engine acceleration) can
// collide with one while being ordinary numeric data. The array holds NUMHANDLINGS
// tHandlingData records at stride 0xDC; each cTransmission starts at the record's
// Gears[0] and its 23 static DWORDs (Gears[6] + flags word + 4 static floats) precede
// the runtime fCurVelocity word, which is deliberately left alone.
constexpr DWORD transmissionArrayBase = 0x00975EA8;   // first cTransmission (Gears[0])
constexpr unsigned transmissionArrayCount = 106;
constexpr unsigned transmissionArrayStride = 0xDC;
constexpr unsigned transmissionStaticWordCount = 23;  // 6*3 gears + 1 flags word + 4 static floats
using TransmissionWords =
    std::array<std::array<DWORD, transmissionStaticWordCount>, transmissionArrayCount>;

template<int Size>
struct SectorPoolFlags {
    DWORD pool{}, entries{}, flags{};
    std::array<BYTE, Size> bytes{};
};

constexpr CallSite idle{0x4A5500, 0x4A56A0};
constexpr CallSite newGameLoad{0x600201, 0x4A5560};
constexpr CallSite gameplayPresent{0x4A5A88, 0x602E80};
constexpr CallSite frontend{0x4A5512, 0x4A5580};
constexpr CallSite timer{0x4A56A7, 0x4D0870};
constexpr CallSite process{0x4A56C0, 0x4A3D30};
constexpr CallSite renderMotionBlur{0x4A59A9, 0x46C150};
constexpr CallSite pads{0x4A3D32, 0x4AAFE0};
constexpr CallSite cutsceneSkipGate{0x4064A4, 0x4AA980};
constexpr CallSite cutsceneSkipApplied{0x4065D5, 0x4BBA40};
constexpr CallSite keyboardCheatInput{0x602987, 0x4AB640};
constexpr CallSite world{0x4A3EE8, 0x4D6E70};
constexpr CallSite retailReplayUpdate{0x4A3EE3, 0x624BE0};
constexpr CallSite retailReplayWrite{0x61EF1C, 0x48E360};
constexpr CallSite retailReplayRead{0x61EE02, 0x48E380};
constexpr CallSite frontendTimer{0x4A558A, 0x4D0870};
constexpr CallSite frontendPads{0x4A559E, 0x4AAFE0};
constexpr CallSite populationUnderBudget{0x4A3E8A, 0x53DEA0};
constexpr CallSite populationOverBudget{0x4A3EA8, 0x53DEA0};
constexpr CallSite pedStreamingGate{0x40F28D, 0x40F980};
constexpr CallSite pedStreamingUpdate{0x40F2DD, 0x40A3F0};
constexpr CallSite pedStreamingScene{0x42BEB7, 0x40A3F0};
constexpr DWORD cdStatusTarget = 0x408820;
constexpr DWORD cdReadTarget = 0x408890;
constexpr DWORD streamingStatusSites[]{0x40C25B, 0x40F1AC, 0x40F1BA};
constexpr DWORD streamingNormalReadSite = 0x40BF59;
constexpr DWORD streamingReadSites[]{streamingNormalReadSite, 0x40BB0A, 0x40BB20, 0x40F1E5};
constexpr CallSite streamingSelect{0x40BC9B, 0x40C040};
constexpr unsigned streamingSelectMask = 0x80;

constexpr DWORD PlaybackBudget(DWORD frames) { return 4000 + frames * 1000 / 25; }

enum Command : LONG { Run, Freeze, Step, ClockStep, Playback, PlaybackArmed, RecordedStep, FreshArmed };
enum RngTraceMode : LONG { RngTraceOff, RngTraceInterval, RngTraceStep, RngTraceFresh, RngTracePlayback };
enum RestoreCommand : LONG { RestoreIdle, RestoreQueued, RestoreApplying };

constexpr bool IsClockStep(LONG command) { return command == ClockStep || command == RecordedStep; }

struct PedestrianDiagnostic {
    std::uint64_t hash;
    DWORD active, nearby;
    bool valid;
};

struct WorldDiagnostic {
    std::uint64_t trafficHash, contactHash;
    DWORD rngSeed, rngValid, nearbyVehicles, nearestVehicle, nearestModel;
    float nearestDistanceSquared;
    DWORD contactCount, firstVehicleContact;
    PedestrianDiagnostic pedestrians;
};

struct SceneLighting {
    unsigned hours, minutes, seconds;
    int oldWeather, newWeather;
    float weatherBlend, wetRoads;
    DWORD skyTop[3], skyBottom[3], extraColour;
    float extraColourBlend;
    DWORD blurRgb[3], blurType, blurAmount, blurAlpha;
    bool extraColourOn, valid;
};

struct AutomobileState {
    std::array<float, 4> controls; // Steering input, wheel angle, throttle and brake.
    std::array<float, 4> suspension, wheelContact;
    std::array<short, 10> steeringHistory;
    DWORD steeringHistoryIndex;
    WORD padMode, controlMask;
    bool valid;
};

struct GameplayState {
    DWORD timerFrame, gameMs;
    float matrix[12];
    DWORD vehicleModel;
    float vehicleMatrix[12], vehicleVelocity[6], vehicleHealth;
    LONG populationBranch;
    SceneLighting lighting;
    AutomobileState automobile;
};

struct PlayerState : GameplayState {
    WorldDiagnostic beforeWorld, afterIdle;
    PopulationBudget budget;
};

enum GameplayPhase : unsigned { BeforeWorld, AfterWorld, AfterIdle, GameplayPhaseCount };
constexpr const char* gameplayPhaseNames[]{"before-world", "after-world", "after-idle"};

enum class AutomobilePhysicsPhase : unsigned { Control, Collision, Shift };
constexpr const char* automobilePhysicsPhaseNames[]{"control", "collision", "shift"};

struct AutomobilePhysicsState {
    std::array<DWORD, 12> matrix;
    std::array<DWORD, 6> velocity;
    std::array<DWORD, 4> suspension, previousSuspension, contact;
    DWORD timeStep;
    std::array<BYTE, 6> entityFlags;
    bool engineGearChange;

    bool operator==(const AutomobilePhysicsState&) const = default;
};

struct AutomobilePhysicsEvent {
    AutomobilePhysicsPhase phase;
    DWORD returnAddress;
    AutomobilePhysicsState before, after;
};

struct AutomobilePhysicsTrace {
    AutomobilePhysicsEvent calls[12];
    unsigned count, dropped;
    bool captured;
};

struct MissionScriptState {
    DWORD instruction, wakeTime;
    std::uint64_t locals;
    WORD depth;
    bool active, condition;

    bool operator==(const MissionScriptState&) const = default;
};

struct MissionScriptTick {
    struct ModelCheck {
        WORD model;
        bool ready;
        bool operator==(const ModelCheck&) const = default;
    };

    std::array<char, 9> name;
    MissionScriptState before, after;
    DWORD commands, firstInstruction, lastInstruction;
    std::uint64_t flow;
    std::array<DWORD, 64> instructionPrefix;
    std::array<ModelCheck, 16> modelChecks;
    unsigned modelCheckCount;

    bool operator==(const MissionScriptTick&) const = default;
};

struct MissionScriptTrace {
    MissionScriptTick ticks[4];
    unsigned count, dropped;
    bool captured;
};

struct GameplayTrace {
    GameplayState states[GameplayPhaseCount];
    unsigned captured;
    AutomobilePhysicsTrace physics;
    MissionScriptTrace scripts;

    void Store(GameplayPhase phase, const GameplayState& state) {
        states[phase] = state;
        captured |= 1U << phase;
    }
};

inline std::uint64_t GameplayDigest(const GameplayState& state, DWORD startFrame = 0, DWORD startMs = 0) {
    std::uint64_t digest = 14695981039346656037ULL;
    auto add = [&](std::uint32_t bits) {
        for (unsigned i = 0; i < 4; ++i) {
            digest ^= bits & 0xff;
            digest *= 1099511628211ULL;
            bits >>= 8;
        }
    };
    add(state.timerFrame - startFrame);
    add(state.gameMs - startMs);
    for (auto field : state.matrix)
        add(std::bit_cast<std::uint32_t>(field));
    add(state.vehicleModel);
    for (auto field : state.vehicleMatrix)
        add(std::bit_cast<std::uint32_t>(field));
    for (auto field : state.vehicleVelocity)
        add(std::bit_cast<std::uint32_t>(field));
    add(std::bit_cast<std::uint32_t>(state.vehicleHealth));
    add(static_cast<std::uint32_t>(state.populationBranch));
    return digest;
}

struct RetailTimerSample {
    DWORD site, frameBefore, frameAfter, msBefore, msAfter;
    DWORD elapsedTicks, ticksPerMs, timeScaleBits, timeStepBits;
    bool virtualClock, tracedClock;
};

constexpr unsigned retailTimerCapacity = 8;
constexpr LONG clockTraceError = 12;
constexpr LONG previewBlurHookError = 14;
constexpr LONG retailMovieTraceError = 18;

struct RetailClockCall {
    DWORD site, ticks, ticksPerMs;
};

struct RetailClockFrame {
    DWORD count;
    RetailClockCall calls[retailTimerCapacity];

    constexpr const RetailClockCall* Match(DWORD index, DWORD site, DWORD ticksPerMs) const {
        if (index >= count || calls[index].site != site || calls[index].ticksPerMs != ticksPerMs)
            return nullptr;
        return &calls[index];
    }
};

struct RetailTimerStep {
    DWORD firstFrame, updates{};
    DWORD updatesBeforeWorld{}, worldStepBits{};
    DWORD clockTraceMismatch{};
    bool ordered = true;
    bool capture{}, reachedWorld{};
    RetailTimerSample samples[retailTimerCapacity]{};

    constexpr void Observe(DWORD beforeUpdate) {
        ordered &= beforeUpdate == firstFrame + updates;
        ++updates;
    }

    constexpr bool Matches(DWORD endFrame) const {
        return ordered && updates && endFrame == firstFrame + updates;
    }
};

struct WantedState {
    LONG level = -1, chaos = -1;
    bool operator==(const WantedState&) const = default;
};

struct WantedChange {
    DWORD site, gameMs, crimeSite;
    LONG crimeType;
    WantedState before, after;
    bool reachedWorld;
};

struct WantedStep {
    WantedState entry, beforeWorld, afterIdle;
    unsigned updateHooks, crimeHooks, count, dropped;
    bool captured, reachedWorld;
    WantedChange changes[8];
};

enum class MissionAudioAction : BYTE { Load, Loaded, Play, Finished, Clear };
enum class MissionAudioMismatch : BYTE { None, Sequence, NotReady };
constexpr unsigned missionAudioCapacity = 12;
constexpr unsigned missionAudioAllHooks = 0x1f;
constexpr LONG missionAudioTraceError = 13;
constexpr LONG engineAudioTraceError = 15;

struct MissionAudioClockCatalog {
    static constexpr unsigned capacity = 1121;
    struct Entry { std::array<char, 9> name; DWORD finishAfter; };
    Entry entries[capacity];
    unsigned count;
    bool pauseStreams;

    DWORD FinishAfter(std::string_view clip) const {
        const auto key = Key(clip);
        for (unsigned i = 0; i < count; ++i)
            if (entries[i].name == key)
                return entries[i].finishAfter;
        return 0;
    }

    bool Add(std::string_view clip, DWORD frames) {
        const auto key = Key(clip);
        if (!key[0] || !frames || frames > captureLimit || count == capacity || FinishAfter(clip))
            return false;
        entries[count++] = {key, frames};
        return true;
    }

private:
    static std::array<char, 9> Key(std::string_view clip) {
        std::array<char, 9> key{};
        if (clip.size() >= key.size())
            return {};
        for (std::size_t i = 0; i < clip.size(); ++i) {
            auto ch = clip[i];
            if (ch >= 'A' && ch <= 'Z')
                ch = static_cast<char>(ch - 'A' + 'a');
            if ((ch < 'a' || ch > 'z') && (ch < '0' || ch > '9') && ch != '_')
                return {};
            key[i] = ch;
        }
        return key;
    }
};

struct MissionAudioClockSample {
    DWORD elapsed, finishAfter;

    constexpr bool Finished() const {
        // Scripts poll before audio service, so they see completion on the following update.
        return finishAfter && elapsed >= finishAfter;
    }

    constexpr DWORD FramesUntilPoll() const {
        return finishAfter && elapsed <= finishAfter ? finishAfter - elapsed + 1 : 0;
    }
};

struct MissionAudioClockSlot {
    DWORD finishAfter, startedAt;
    bool started;

    bool operator==(const MissionAudioClockSlot&) const = default;

    void Start(DWORD frame) {
        if (finishAfter) {
            startedAt = frame;
            started = true;
        }
    }

    MissionAudioClockSample Sample(DWORD frame) const {
        return started ? MissionAudioClockSample{frame - startedAt, finishAfter} : MissionAudioClockSample{};
    }
};

struct MissionAudioEvent {
    ULONGLONG wallMs;
    DWORD gameMs, slot;
    MissionAudioAction action;
    BYTE result, liveResult;
    std::array<char, 9> clip;
    MissionAudioClockSample clock;
};

struct MissionAudioStep {
    unsigned count, dropped, mismatchCall;
    bool captured;
    MissionAudioMismatch mismatch;
    MissionAudioEvent events[missionAudioCapacity];

    bool Complete() const {
        return captured && !dropped && count <= missionAudioCapacity && mismatch == MissionAudioMismatch::None;
    }
};

inline MissionAudioMismatch ApplyMissionAudioResult(const MissionAudioEvent* expected, MissionAudioEvent& actual) {
    if (!expected || expected->action != actual.action || expected->slot != actual.slot ||
        expected->clip != actual.clip)
        return MissionAudioMismatch::Sequence;
    // The script may immediately ask retail to play the loaded asset.
    if (actual.action == MissionAudioAction::Loaded && expected->result == 1 && actual.liveResult != 1)
        return MissionAudioMismatch::NotReady;
    actual.result = expected->result;
    return MissionAudioMismatch::None;
}

constexpr unsigned engineAudioCapacity = 4;

struct EngineAudioQuery {
    DWORD channel;
    BYTE result, liveResult;
};

struct EngineAudioStep {
    unsigned count, dropped, mismatchCall;
    bool captured;
    EngineAudioQuery queries[engineAudioCapacity];

    bool Complete() const {
        return captured && !dropped && !mismatchCall && count <= engineAudioCapacity;
    }

    BYTE Observe(DWORD channel, BYTE liveResult, const EngineAudioStep* expected) {
        if (count == engineAudioCapacity) {
            ++dropped;
            return liveResult;
        }
        const auto index = count++;
        auto& query = queries[index];
        query = {channel, liveResult, liveResult};
        if (expected && !mismatchCall) {
            if (index < expected->count && expected->queries[index].channel == channel)
                query.result = expected->queries[index].result;
            else
                mismatchCall = index + 1;
        }
        return query.result;
    }

    void Finish(const EngineAudioStep* expected) {
        if (expected && !mismatchCall && (count != expected->count || dropped))
            mismatchCall = count + 1;
    }
};

struct ControlFrame {
    InputStates input;
    KeyboardEvents keyboardEvents;
    std::uint64_t gameplay;
    DWORD rngSeed;
    bool sampled, verified, rngValid, fireHeld, retailReplay;
    RetailMovieStep retail;
    unsigned inputMismatch;
    WorldInputSample worldInput;
    DWORD rngStepBefore, rngStepAfter, rngDraws, rngSeedCalls;
    DWORD rngWorldSeed, rngDrawsBeforeWorld, rngSeedCallsBeforeWorld;
    bool rngStepValid, rngWorldValid, rngChainMatched;
    RetailTimerStep retailTimer;
    WantedStep wanted;
    MissionAudioStep missionAudio;
    EngineAudioStep engineAudio;
    GameplayTrace gameplayTrace;
    bool retailTimerMatched;
    PopulationBudget budget;
};

struct ControlBoundary {
    LONG cursor, timerFrame, milliseconds, worldCalls, clockSamples;
    DWORD clockRemainder;
    DWORD rngSeed, rngValid;
    DWORD cdLastSector;
    bool cdLastSectorValid, retailPlaying;
    InputStates input;
    ControlFrame lastStep;
    GameplayTelemetry player;
    SceneLighting lighting;
    std::array<MissionAudioClockSlot, 2> dialogue;
    std::uint64_t gameplayDigest;
    bool gameplayDigestValid;
    MemoryTelemetry memory;
};

// A saved numeric word inside a validated, pointer-free asset array.
struct CheckpointAssetWord {
    DWORD ownerField, array, address, value;
};
constexpr unsigned checkpointAssetWordLimit = 4096;

// A saved numeric word in an entity pool (building/dummy/object). These are the
// entity matrices/positions/bounds whose floats can collide with a graphics object
// address and get rewritten by the provider's broad remap at load.
struct CheckpointEntityWord {
    DWORD address, value;
};
constexpr unsigned checkpointEntityWordLimit = 512;
// Pools verified to hold float data with graphics-address collisions. A third
// candidate (0x009B3A5C, 1385 entries) is deliberately excluded: it reports 93
// already-tainted words, which suggests it stores pointer-like data rather than
// coordinates, so restoring floats there is unsafe until it is identified.
constexpr DWORD entityPoolGlobals[] = {0x0097C248, 0x009723C8};  // building, dummy
constexpr unsigned entityPoolCount = std::size(entityPoolGlobals);

// Candidate globals whose snapshot word matches a graphics address but whose
// frame-0 value is text/float (potential broad-remap corruption beyond the
// fields the controller already repairs). Used by the HUD/message diagnostic.
constexpr DWORD checkpointLiveScanWords[] = {
    0x0068659C, 0x0069FF30, 0x006A7CD0, 0x006B93E8, 0x006C0CD8, 0x006C8468,
    0x006CFE60, 0x006D3390, 0x006DB0C0, 0x006DB0C4, 0x006EDF4C, 0x00786C30,
    0x00786C34, 0x00786C38, 0x00786C3C, 0x0078700C, 0x00787014, 0x00787684,
    0x0078768C, 0x007D08A4, 0x0085F748, 0x00860BE4, 0x009A9080, 0x009AF890,
    0x009CB714, 0x009E9058, 0x009F8950, 0x00A0A098};
constexpr unsigned checkpointLiveScanCount = std::size(checkpointLiveScanWords);

// Dump-only probe of the ped clump/geometry chain. The provider's broad remap
// can rewrite bone-matrix translations, which stretches every vertex bound to
// that bone (long shoulder, long nose). This records a raw window of each
// geometry header so the plugin layout can be identified from real data before
// any restore writes live memory.
constexpr unsigned skinDumpEntries = 8;
constexpr unsigned skinDumpWords = 64;
struct SkinDumpEntry {
    DWORD model, clump, geometry;
    unsigned anomaly;
    DWORD anomalyIndex[8];
    DWORD anomalyValue[8];
    DWORD words[skinDumpWords];
    // First 8 DWORDs at each geometry pointer that could head the material
    // list (indices 20, 21, 22). RpMaterialList starts with the material
    // array pointer and a small count, so this identifies it from real data.
    DWORD probe[3][8];
    // The material list looks inline at geometry+0x64 (the header word 13
    // points there for several models), holding {materials, count, space}.
    // These follow materials[0] and the first address-like word in it, which
    // should head the texture record.
    DWORD inline64[8];
    DWORD mat0[8];
    DWORD tex0[8];
};

struct ControlRestore {
    LONG cursor, timerFrame, milliseconds, worldCalls;
    DWORD clockRemainder, liveSeed, savedSeed;
    DWORD liveCdLastSector, savedCdLastSector;
    bool restoreRng, restoreCdLastSector;
    InputStates input;
    std::array<MissionAudioClockSlot, 2> dialogue;
    std::uint64_t gameplayDigest;
    bool checkGameplayDigest;
    bool restorePathConnections;
    PathConnections pathConnections;
    StreamingInfoStates streamingInfoStates;
    PathNodeFirstLinks pathNodeFirstLinks;
    SectorPoolFlags<sectorNodePoolSize> sectorNodes;
    SectorPoolFlags<sectorEntryPoolSize> sectorEntries;
    unsigned assetWordCount;
    std::array<CheckpointAssetWord, checkpointAssetWordLimit> assetWords;
    unsigned entityWordCount;
    // Entity-pool words that already hold a graphics pointer at save time, i.e.
    // the archived snapshot itself is tainted. They are reported but not
    // restored, because there is no clean value at that address to restore.
    unsigned entityTaintedCount;
    std::array<CheckpointEntityWord, checkpointEntityWordLimit> entityWords;
    TransmissionWords transmissionWords;
};

struct LiveTelemetry {
    LONG cursor, timerFrame;
    GameplayTelemetry player;
    MemoryTelemetry memory;
    std::uint32_t ammoSpent;
    ShotTiming shotTiming;
    bool retailPlaying;
};

constexpr DWORD startupTimerSites[]{0x406893, 0x406898, 0x42C165, 0x42C550, 0x42C752, 0x459410,
                                    0x45ADA2, 0x498F99, 0x4A31FC, 0x4A34E7, 0x4A40AC, 0x4BD651};

constexpr bool ValidClockCall(const RetailClockCall& call, bool outer) {
    if (!call.ticksPerMs || call.ticksPerMs > 1'000'000 || call.ticks > 0x7fff'ffff)
        return false;
    if (outer)
        return call.site == timer.address;
    for (const auto site : startupTimerSites)
        if (call.site == site)
            return true;
    return false;
}

inline RetailClockFrame CapturedClock(const RetailTimerStep& timerStep) {
    RetailClockFrame clock{};
    if (!timerStep.capture || !timerStep.ordered || timerStep.clockTraceMismatch ||
        !timerStep.updates || timerStep.updates > retailTimerCapacity)
        return clock;
    for (DWORD i = 0; i < timerStep.updates; ++i) {
        const auto& sample = timerStep.samples[i];
        auto& call = clock.calls[i];
        call = {sample.site, sample.elapsedTicks, sample.ticksPerMs};
        if (sample.virtualClock != (i == 0) || !ValidClockCall(call, i == 0))
            return {};
    }
    clock.count = timerStep.updates;
    return clock;
}
constexpr LONG startupTimerFrames = 120;
constexpr LONG startupTimerCapacity = 512;
constexpr unsigned startupRngCapacity = 64;
constexpr LONG startGameMenuUpdate = 180;
constexpr LONG newGameMenuUpdate = 240;
constexpr LONG menuNavigationLead = 4;
constexpr LONG fixedMenuUpdateLimit = 480;
constexpr DWORD fixedMenuInitialSeed = 0x237C228A;
constexpr DWORD FrontendPauseTime(DWORD origin, LONG update) {
    return origin + static_cast<DWORD>(1000ULL * update / 30);
}

struct StartupTimerEvent {
    LONG frame;
    DWORD site, timerBefore, timerAfter, msBefore, msAfter;
    bool virtualClock;
};

struct StartupRngCaller {
    DWORD address, draws, seeds, lastSeedArgument;
};

struct StartupMenuSelection {
    LONG update, page, entry, fade;
    bool gameNotLoaded, navigationAllowed, applied;
};

constexpr LONG openingHooksError = 16;
constexpr LONG openingClockBoundaryError = 17;

struct OpeningDiagnostic {
    bool enabled, loaded, startsInCutscene, startsWithPlayer;
    bool replayClock, parkAfterPlayback;
    unsigned hookMask;
    DWORD loadFrame, loadMs, startFrame, startMs, startStage;
    DWORD clockStartFrame, clockStartMs;
    WORD startControlMask;
    LONG earlierIdles, firstPresent, firstSkipCheck, acceptedSkip;
    struct {
        LONG update;
        unsigned worldCalls, clockSamples, inputChannels;
        bool padApplied, keysApplied, inputMatched, timerMatched, playerSampleAttempted;
        bool userPause, codePause, menuActive, cutsceneWorld;
        WORD controlMask;
        BYTE observedEnterOld, observedEnterNew;
    } failure;
};

struct StartupDiagnostic {
    volatile LONG sawFrontend, started;
    DWORD menuFrame, menuMs, menuSeed, menuSeedValid;
    LONG frontendCalls, worldCalls, cutsceneIdles, disabledIdles;
    DWORD rngDraws, rngSeeds, rngUnlisted, rngCallerCount;
    bool rngTracing, rngChainMatched;
    StartupRngCaller rngCallers[startupRngCapacity];
    DWORD timerHookMask;
    volatile LONG timerEventCount, timerEventsDropped;
    StartupTimerEvent timerEvents[startupTimerCapacity];
    HWND fixedMenuWindow;
    ULONGLONG firstMenuTick;
    LONG menuUpdates, menuSelections;
    DWORD menuClockOrigin, menuClockLast, menuClockHooks;
    LONG menuClockSamples, menuExtraClockSamples;
    unsigned menuHeldKey;
    StartupMenuSelection menuAttempts[4];
    OpeningDiagnostic opening;
};

constexpr LONG rngTraceLimit = 1024;
struct RngEvent {
    volatile LONG stamp;
    DWORD thread, caller, seed, argument;
    bool seedCall;
};

struct PlaybackRngEvent {
    DWORD caller, seed, argument, audioServiceCaller;
    bool seedCall;
};

struct PopulationSample {
    LONG wanted, chaos, area, pedCount;
    BYTE startupCountdown, spawnBlocked;
};

struct PopulationTrace {
    PopulationSample entry, firstAdd, exit;
    DWORD firstAddSite;
    unsigned hookMask, addCalls;
    int allowGenerate;
    bool observed;
};

struct PedestrianPathSearch {
    DWORD entryNode, exitNode, firstNode, nodeCount;
    std::array<float, 2> center;
    std::array<float, 4> limits;
    std::array<DWORD, 12> cameraMatrix;
    std::array<DWORD, 10> frustum;
    std::array<float, 3> position;
    int nodeA, nodeB;
    unsigned rngIndex, rngCalls, groundChecks, groundHits;
    unsigned candidateCount;
    struct Candidate {
        int nodeA, nodeB;
        unsigned draws;
    } candidates[64];
    std::array<float, 3> lastGroundPoint;
    float lastGroundHeight;
    bool found;
};

struct DustSpawnSample {
    std::array<float, 3> position, camera;
    float rangeSquared;
    bool poolAvailable, spawned;
};

struct PlaybackRngTrace {
    unsigned frame;
    DWORD startSeed, worldSeed, endSeed;
    unsigned count, dropped, beforeWorldCount, beforeWorldDropped;
    bool started, reachedWorld, worldSeedValid, ended, endSeedValid;
    PopulationTrace population;
    unsigned pathSearchCount;
    PedestrianPathSearch pathSearches[8];
    bool dustHook;
    unsigned dustCount;
    DustSpawnSample dust[16];
    PlaybackRngEvent events[2048];
};

struct ExpectedRng {
    DWORD seed;
    bool valid;
};

constexpr unsigned pedStreamSlots = 16;
struct PedStreamState {
    LONG countdown, group, selectedCount, requests, channelError;
    LONG channelState[2];
    bool initialized, groupValid, sampledModels;
    struct Slot {
        LONG model, references, loadState;
        bool selected;
    } slots[pedStreamSlots];
};

struct PedStreamFrame {
    unsigned gateCalls, zoneCalls, sceneCalls;
    LONG gateRequests, gateArea, gateCountdown;
    BYTE gateDisabled, gateCutscene, gatePriority, gateReplay;
    bool sampledAfterPads, sampledBeforeWorld, sampleModels;
    PedStreamState before, after;
};

enum class PedStreamMode { Calls, Boundaries, Once, Countdown, Gate };
struct PedStreamOptions {
    unsigned frame = 0;
    PedStreamMode mode = PedStreamMode::Calls;
    unsigned secondFrame = 0;
};

struct PedStreamTrace {
    unsigned target, secondTarget, limit, hookMask;
    PedStreamMode mode;
    bool sampledInitial, sampledTarget;
    PedStreamState initial, targetState;
    LONG countdowns[captureLimit];
    PedStreamFrame frames[captureLimit];
};

struct StreamIoEvent {
    unsigned frame;
    DWORD site, sector, sectors;
    LONG channel, result, requests, channelState;
    LONG models[4];
    BYTE priority;
    bool read;
};

struct StreamIoPriority {
    BYTE entry, beforeWorld, afterIdle;
};

struct StreamIoCandidate {
    DWORD model, sector, sectors;
    BYTE state, flags;
};

struct StreamIoSelection {
    unsigned frame, candidateCount;
    DWORD lastSector, seekSector;
    LONG priorityOnly, requests, priorityRequests, selected;
    BYTE loadingPriority;
    bool queueTruncated, invalidQueue;
    StreamIoCandidate candidates[64];
};

struct StreamIoTrace {
    unsigned limit, hookMask, count, dropped;
    unsigned selectionCount, emptySelections, selectionsDropped, firstNormalReadFrame;
    DWORD initialLastSector;
    StreamIoPriority priority[captureLimit];
    StreamIoEvent events[1024];
    StreamIoSelection selections[16];
};

struct RetailReplayEvent {
    DWORD timerBefore, timerAfter, msBefore, msAfter;
    BYTE modeBefore, modeAfter, keys;
    bool stepped;
};

constexpr unsigned retailTestOpen = 1, retailTestExit = 22, retailTestFrames = 53;

struct RetailTestFrame {
    RetailReplayEvent update;
    bool observed;
};

struct RetailTestTrace {
    bool active, writeOpened, readOpened;
    char clipPath[MAX_PATH];
    RetailTestFrame frames[retailTestFrames];
};

struct FadePreviewSample {
    DWORD frame, status, alpha, direction, renderRngDraws;
    WORD controlMask;
    bool sampled, fading, cutscene, splash, black, movementReady, showedWorld, hidOverlay;
};

struct Report {
    volatile LONG status, command, commandDeadline;
    DWORD attachAddress, attachObserved;
    volatile LONG idleCalls, frontendCalls, skipped, worldCalls, completed, messages;
    volatile LONG idleOrder, frontendOrder, timerFrames, milliseconds;
    volatile LONG clockSamples, clockTicks, ticksPerMs, timeScaleBits, timeStepBits, clockRejected;
    volatile LONG captureState, inputCount;
    volatile LONG playbackCount, played, verified, playbackError, playbackDone;
    DWORD playbackExtraTimerTicks;
    bool movieRetailEnabled;
    bool populationBudgetHooks;
    char movieRetailPath[MAX_PATH];
    std::uint64_t controlRetailClip;
    RetailMovieStep playbackRetail[captureLimit];
    RetailMovieStep controlReplayRetail;
    bool previewWithoutBlur, traceAutomobilePhysics, traceMissionScripts;
    unsigned missionScriptHooks;
    volatile LONG previewBlurSkipped;
    volatile LONG previewWithoutFade, previewFadeHooks, previewFadeDraws, previewFadeWorldFrames;
    volatile LONG previewFadeListBuilds, previewFadeQueueChanges, previewFadePreRenderSkipped;
    FadePreviewSample previewFadeSample;
    struct { DWORD firstFrame, lastFrame, observedUpdates; } playbackTimerMismatch;
    LONG clockTraceFrames;
    RetailClockFrame clockTrace[captureLimit];
    RetailTimerStep playbackTimers[captureLimit];
    WantedStep playbackWanted[captureLimit];
    MissionAudioStep playbackMissionAudio[captureLimit];
    GameplayTrace playbackGameplay[captureLimit];
    LONG missionAudioTraceFrames;
    MissionAudioStep missionAudioTrace[captureLimit];
    unsigned missionAudioHooks;
    bool missionAudioClockHook;
    MissionAudioClockCatalog missionAudioClock;
    bool missionAudioStatusHook;
    bool engineAudioHook;
    LONG engineAudioTraceFrames;
    EngineAudioStep playbackEngineAudio[captureLimit], engineAudioTrace[captureLimit];
    volatile LONG restoreGameMs, armed, restored;
    volatile LONG beforeRestoreSeed, beforeRestoreSeedValid;
    DWORD attachSeed, attachSeedValid;
    StartupDiagnostic startup;
    volatile LONG controlActive, controlParked, controlCursor, controlVersion, controlInterrupted;
    volatile LONG liveTelemetryEnabled, liveTelemetryVersion;
    LiveTelemetry liveTelemetry;
    volatile LONG controlContinuousEpoch;
    volatile LONG controlRestorePending, controlRestoreAccepted, controlForceSample;
    bool rebaseCheckpointDirectory;
    volatile LONG checkpointDirectoryResult;
    unsigned checkpointPathLinksRestored;
    unsigned checkpointPathNodeIndicesRestored;
    unsigned checkpointStreamingStatesRestored;
    unsigned checkpointSectorFlagsRestored;
    unsigned checkpointAssetWordsRestored;
    unsigned checkpointAssetWordsSkipped;
    unsigned checkpointTransmissionWordsRestored;
    unsigned checkpointEntityWordsRestored;
    DWORD checkpointLiveScan[checkpointLiveScanCount];
    unsigned skinDumpCount;
    unsigned skinScanModels;
    SkinDumpEntry skinDump[skinDumpEntries];
    volatile LONG controlRecordKeys, controlKeyOverflow;
    bool controlTraceRng;
    ControlRestore controlRestore;
    InputStates controlReplayInput;
    WorldInputSample controlReplayWorldInput;
    KeyboardEvents controlReplayKeys;
    RetailClockFrame controlReplayClock;
    MissionAudioStep controlReplayAudio;
    EngineAudioStep controlReplayEngineAudio;
    PopulationBudget controlReplayBudget;
    struct { int x, y; bool enabled; } controlMouse;
    ControlBoundary controlBoundary;
    volatile LONG retailReplayHook, retailReplayFileHooks, retailReplayCount, retailReplayDropped;
    RetailReplayEvent retailReplayEvents[64];
    RetailTestTrace retailTest;
    volatile LONG cutsceneHookMask, cutsceneSkip, cutsceneSampleFrame, cutsceneGateFrame;
    volatile LONG cutsceneAcceptedFrame, cutsceneAcceptedCount;
    volatile LONG rngTraceInstalled, rngTraceActive, rngTraceWriteCount, rngTraceWriters;
    DWORD gameThread;
    RngEvent rngEvents[rngTraceLimit];
    bool traceFirstRngMismatch, foundRngMismatch;
    ExpectedRng expectedRng[captureLimit];
    PlaybackRngTrace playbackRng;
    PedStreamTrace pedStream;
    StreamIoTrace streamIo;
    PlayerState playerBefore, playerAfter[captureLimit];
    InputSample inputs[captureLimit];
    // Appended so a stale DLL/controller pair cannot shift the fields above.
    volatile LONG constantRng, rngReseeds;
    // Structural float restore. At load, live memory equals the snapshot until
    // the provider's remap runs, so any live word that became pointer-shaped
    // over a snapshot float is damage. Filled by the controller from the
    // checkpoint file, applied by the DLL at the frozen boundary.
    FloatWordRestore floatRestore;
    volatile LONG checkpointFloatWordsRestored;
    PoolDumpEntry poolDump[poolDumpLimit];
    volatile LONG poolDumpCount;
    // Appended last for the same ABI reason as the fields above.
    volatile LONG traceScriptCommands;
    volatile LONG scriptCommandListsUsed;
    ScriptCommandList scriptCommandList[scriptCommandLists];
    volatile LONG scriptCommandCalls;
    volatile LONG scriptCommandHookMask;
};

inline void MappingName(wchar_t (&name)[64], DWORD pid) {
    swprintf_s(name, L"Local\\VcTasJpProbe67-%lu", pid);
}
inline LONG Read(volatile LONG& value) {
    return InterlockedCompareExchange(&value, 0, 0);
}
}
