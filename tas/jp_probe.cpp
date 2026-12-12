#include "jp_probe.h"

#include <algorithm>
#include <array>
#include <bit>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <intrin.h>
#include <memory>

namespace {
jp::Report* report;
LONG order;
bool clockStep;
bool sampleVirtualClock;
bool clockHookInstalled;
DWORD clockRemainder;
jp::InputSample* playbackFrame;
jp::PedStreamFrame* streamingFrame;
thread_local unsigned streamIoFrame;
bool playbackApplied, playbackVerified;
bool playbackKeysApplied;
bool cutsceneSkipAccepted;
WORD controlsAfterPads;
unsigned playbackWorldCalls, playbackClockSamples;
DWORD lastArmedFrame;
LONG populationBranch;
jp::PopulationBudget populationBudget, replayPopulationBudget;
bool controlledPopulationBudget;
DWORD streamingBudgetStart, populationBudgetStart;
bool rngTlsMapped;
bool rngTlsLayout;
jp::WorldDiagnostic beforeWorld;
jp::ControlFrame controlFrame;
bool movieRetailUpdate;
jp::RetailMovieStep retailStep;
bool retailWriteOpened;
thread_local jp::RetailTimerStep* observedRetailTimer;
thread_local jp::GameplayTrace* activeGameplayTrace;
thread_local jp::AutomobilePhysicsTrace* activeAutomobilePhysics;
thread_local const BYTE* tracedAutomobile;
thread_local jp::MissionScriptTick* activeMissionScript;
thread_local const BYTE* tracedMissionScript;
thread_local const jp::RetailClockFrame* replayClock;
thread_local DWORD replayClockSite;
bool controlStepping, controlReplaying, controlKeysApplied;
jp::KeyboardEvents queuedKeyboardEvents;
bool keyboardQueueOverflow;
DWORD expectedStepSeed;
DWORD expectedStartupSeed;
bool fixedFrontendClock;
DWORD fixedFrontendPauseTime;
thread_local bool fadeRenderRngActive;
thread_local std::array<DWORD, 3> fadeRenderRngRecord;
thread_local jp::PedestrianPathSearch* activePathSearch;

template<class T>
T ReadField(const BYTE* entity, unsigned offset) {
    T value;
    std::memcpy(&value, entity + offset, sizeof value);
    return value;
}

template<class T>
T ReadGlobal(DWORD address) {
    return ReadField<T>(reinterpret_cast<const BYTE*>(address), 0);
}

constexpr DWORD cdLastSectorGetter = 0x408810, cdLastSector = 0x6F4710;

bool CdLastSectorLayoutMatches() {
    constexpr BYTE getter[]{0xA1, 0x10, 0x47, 0x6F, 0, 0xC3};
    static const bool matches = std::memcmp(reinterpret_cast<const void*>(cdLastSectorGetter),
                                            getter, sizeof(getter)) == 0;
    return matches;
}

using RngLookup = const BYTE* (__cdecl*)(int);

void TraceStartupRng(DWORD caller, DWORD seed, bool seedCall, DWORD argument) {
    auto& startup = report->startup;
    startup.rngChainMatched &= seed == expectedStartupSeed;
    if (seedCall) {
        ++startup.rngSeeds;
        expectedStartupSeed = argument;
    } else {
        ++startup.rngDraws;
        expectedStartupSeed = seed * jp::rngMultiplier + jp::rngIncrement;
    }
    unsigned index = 0;
    while (index < startup.rngCallerCount && startup.rngCallers[index].address != caller)
        ++index;
    if (index == jp::startupRngCapacity) {
        ++startup.rngUnlisted;
        return;
    }
    auto& observed = startup.rngCallers[index];
    if (index == startup.rngCallerCount) {
        observed.address = caller;
        ++startup.rngCallerCount;
    }
    if (seedCall) {
        ++observed.seeds;
        observed.lastSeedArgument = argument;
    } else {
        ++observed.draws;
    }
}

void TraceFrameRng(DWORD caller, DWORD seed, bool seedCall, DWORD argument, DWORD audioServiceCaller) {
    auto& trace = report->playbackRng;
    if (trace.count < std::size(trace.events))
        trace.events[trace.count++] = {caller, seed, argument, audioServiceCaller, seedCall};
    else
        ++trace.dropped;
}

void TraceRng(const BYTE* record, DWORD caller, bool seedCall, DWORD argument, DWORD audioServiceCaller = 0) {
    const auto mode = report->rngTraceActive;
    if (!record || mode == jp::RngTraceOff)
        return;
    if (mode == jp::RngTraceStep || mode == jp::RngTraceFresh || mode == jp::RngTracePlayback) {
        const auto lastError = GetLastError();
        const auto thread = GetCurrentThreadId();
        SetLastError(lastError);
        if (thread == report->gameThread) {
            const auto seed = ReadField<DWORD>(record, jp::rngSeedOffset);
            if (mode == jp::RngTraceFresh) {
                TraceStartupRng(caller, seed, seedCall, argument);
            } else if (mode == jp::RngTracePlayback) {
                TraceFrameRng(caller, seed, seedCall, argument, audioServiceCaller);
            } else {
                if (report->controlTraceRng)
                    TraceFrameRng(caller, seed, seedCall, argument, audioServiceCaller);
                controlFrame.rngChainMatched &= seed == expectedStepSeed;
                if (seedCall) {
                    ++controlFrame.rngSeedCalls;
                    expectedStepSeed = argument;
                } else {
                    ++controlFrame.rngDraws;
                    expectedStepSeed = seed * jp::rngMultiplier + jp::rngIncrement;
                }
            }
        }
        return;
    }
    InterlockedIncrement(&report->rngTraceWriters);
    if (jp::Read(report->rngTraceActive) == jp::RngTraceInterval) {
        const auto ticket = InterlockedIncrement(&report->rngTraceWriteCount);
        auto& event = report->rngEvents[(ticket - 1) % jp::rngTraceLimit];
        InterlockedExchange(&event.stamp, 0);
        const auto lastError = GetLastError();
        event.thread = GetCurrentThreadId();
        SetLastError(lastError);
        event.caller = caller;
        event.seed = ReadField<DWORD>(record, jp::rngSeedOffset);
        event.argument = argument;
        event.seedCall = seedCall;
        InterlockedExchange(&event.stamp, ticket);
    }
    InterlockedDecrement(&report->rngTraceWriters);
}

__declspec(noinline) const BYTE* __cdecl TraceDraw(int create) {
    if (fadeRenderRngActive) {
        ++report->previewFadeSample.renderRngDraws;
        return reinterpret_cast<const BYTE*>(fadeRenderRngRecord.data());
    }
    // RNG entry pushes EBX, then the lookup argument. The RNG caller is three
    // words above this wrapper's return address.
    const auto stack = static_cast<const DWORD*>(_AddressOfReturnAddress());
    const auto record = reinterpret_cast<RngLookup>(jp::rngTlsLookup)(create);
    if (stack[3] == 0x438105 && activePathSearch) {
        auto& path = *activePathSearch;
        // The checked path-search prologue reserves 0x70 bytes of locals.
        // At this call the retail routine uses +0x0C for the attempt and
        // +0x10 / +0x14 for the two path-node indices.
        if (stack[4 + 0x0C / 4] == 0)
            ++path.candidateCount;
        if (path.candidateCount && path.candidateCount <= std::size(path.candidates)) {
            auto& candidate = path.candidates[path.candidateCount - 1];
            candidate.nodeA = static_cast<int>(stack[4 + 0x14 / 4]);
            candidate.nodeB = static_cast<int>(stack[4 + 0x10 / 4]);
            ++candidate.draws;
        }
    }
    DWORD serviceCaller = 0;
    if (stack[3] == 0x5F83BB &&
        (report->rngTraceActive == jp::RngTracePlayback ||
         (report->rngTraceActive == jp::RngTraceStep && report->controlTraceRng))) {
        // The audio manager pushes EBX and EBP. Its wrapper reserves eight bytes.
        // Check both frames before reading the caller of the wrapper.
        constexpr BYTE manager[]{0x53, 0x55, 0x31, 0xED, 0x89, 0xCB, 0xE8, 0x65, 0x06, 0x05, 0x00};
        constexpr BYTE wrapper[]{0x83, 0xEC, 0x08, 0x89, 0x4C, 0x24, 0x04, 0xB9, 0x20, 0xA7, 0x78, 0x00,
                                 0xE8, 0x6F, 0xE9, 0xFF, 0xFF};
        static const bool matches =
            std::memcmp(reinterpret_cast<const void*>(0x5F83B0), manager, sizeof manager) == 0 &&
            std::memcmp(reinterpret_cast<const void*>(0x5F9A30), wrapper, sizeof wrapper) == 0;
        if (matches && stack[6] == 0x5F9A41)
            serviceCaller = stack[9];
    }
    TraceRng(record, stack[3], false, 0, serviceCaller);
    return record;
}

__declspec(noinline) const BYTE* __cdecl TraceSeed(int create) {
    if (fadeRenderRngActive)
        return reinterpret_cast<const BYTE*>(fadeRenderRngRecord.data());
    // Seed entry pushes just the lookup argument. Its own argument follows
    // the RNG caller's return address.
    const auto stack = static_cast<const DWORD*>(_AddressOfReturnAddress());
    const auto record = reinterpret_cast<RngLookup>(jp::rngTlsLookup)(create);
    TraceRng(record, stack[2], true, stack[3]);
    return record;
}

bool InstallRngTrace() {
    auto draw = reinterpret_cast<BYTE*>(jp::rngDrawEntry);
    auto seed = reinterpret_cast<BYTE*>(jp::rngSeedEntry);
    constexpr BYTE drawOriginal[]{0x53, 0x6A, 0x01, 0xE8, 0x38, 0xFB, 0x01, 0x00};
    constexpr BYTE seedOriginal[]{0x6A, 0x01, 0xE8, 0xF9, 0xFA, 0x01, 0x00, 0x59};
    if (std::memcmp(draw, drawOriginal, 8) || std::memcmp(seed, seedOriginal, 8))
        return false;
    auto replacement = [](const BYTE (&original)[8], DWORD entry, unsigned operand, RngLookup hook) {
        BYTE bytes[8];
        std::memcpy(bytes, original, sizeof bytes);
        const DWORD relative = reinterpret_cast<DWORD>(hook) - (entry + operand + 4);
        std::memcpy(bytes + operand, &relative, sizeof relative);
        return ReadField<LONG64>(bytes, 0);
    };
    const auto drawBefore = ReadField<LONG64>(drawOriginal, 0);
    const auto seedBefore = ReadField<LONG64>(seedOriginal, 0);
    const auto drawAfter = replacement(drawOriginal, jp::rngDrawEntry, 4, TraceDraw);
    const auto seedAfter = replacement(seedOriginal, jp::rngSeedEntry, 3, TraceSeed);
    constexpr SIZE_T span = jp::rngSeedEntry - jp::rngDrawEntry + 8;
    DWORD protection;
    if (!VirtualProtect(draw, span, PAGE_EXECUTE_READWRITE, &protection))
        return false;
    // Each eight-byte region is aligned, so the rel32 updates are atomic
    // even if a game worker uses the runtime RNG during attachment.
    auto drawCode = reinterpret_cast<volatile LONG64*>(draw);
    auto seedCode = reinterpret_cast<volatile LONG64*>(seed);
    const bool drew = InterlockedCompareExchange64(drawCode, drawAfter, drawBefore) == drawBefore;
    const bool seeded = drew && InterlockedCompareExchange64(seedCode, seedAfter, seedBefore) == seedBefore;
    if (drew && !seeded)
        InterlockedCompareExchange64(drawCode, drawBefore, drawAfter);
    FlushInstructionCache(GetCurrentProcess(), draw, span);
    DWORD ignored;
    VirtualProtect(draw, span, protection, &ignored);
    return seeded;
}

void AddHash(std::uint64_t& hash, std::uint32_t data) {
    for (unsigned i = 0; i < 4; ++i) {
        hash ^= data & 0xff;
        hash *= 1099511628211ULL;
        data >>= 8;
    }
}

struct Pool {
    const BYTE* entries;
    const BYTE* flags;
    int size;
};

constexpr std::uint64_t diagnosticHashBasis = 14695981039346656037ULL;
constexpr float nearbyDistanceSquared = 30.0f * 30.0f;

bool OccupiesPoolSlot(const Pool* pool, const BYTE* entity, unsigned stride) {
    if (!pool || !pool->entries || !pool->flags || !entity || pool->size < 1 || pool->size > 1024)
        return false;
    const auto start = reinterpret_cast<std::uintptr_t>(pool->entries);
    const auto address = reinterpret_cast<std::uintptr_t>(entity);
    const auto offset = address - start;
    const auto slot = offset / stride;
    return address >= start && offset % stride == 0 && slot < static_cast<unsigned>(pool->size) &&
           (pool->flags[slot] & 0x80) == 0;
}

jp::PedestrianDiagnostic ReadPedestrians(const Pool* pool, const BYTE* player, const BYTE* center) {
    if (!pool || pool->size != jp::pedestrianPoolSize || !OccupiesPoolSlot(pool, player, jp::pedestrianStride))
        return {};

    jp::PedestrianDiagnostic sample{diagnosticHashBasis, 0, 0, true};
    const auto x = ReadField<float>(center, 0x34);
    const auto y = ReadField<float>(center, 0x38);
    const auto z = ReadField<float>(center, 0x3C);
    for (int slot = 0; slot < pool->size; ++slot) {
        const auto flags = pool->flags[slot];
        const auto entry = pool->entries + slot * jp::pedestrianStride;
        if ((flags & 0x80) || entry == player)
            continue;
        ++sample.active;
        const auto dx = ReadField<float>(entry, 0x34) - x;
        const auto dy = ReadField<float>(entry, 0x38) - y;
        const auto dz = ReadField<float>(entry, 0x3C) - z;
        if (dx * dx + dy * dy + dz * dz <= nearbyDistanceSquared)
            ++sample.nearby;
        AddHash(sample.hash, (static_cast<DWORD>(slot) << 8) | flags);
        AddHash(sample.hash, ReadField<WORD>(entry, 0x5C));
        AddHash(sample.hash, entry[0x50]);
        // Forward vector, position, linear velocity.
        for (auto field : {0x14u, 0x18u, 0x1Cu, 0x34u, 0x38u, 0x3Cu, 0x70u, 0x74u, 0x78u})
            AddHash(sample.hash, ReadField<DWORD>(entry, field));
    }
    return sample;
}

BYTE* RngRecord() {
    if (!rngTlsLayout)
        return nullptr;
    const auto lastError = GetLastError();
    const auto record = static_cast<BYTE*>(TlsGetValue(
        *reinterpret_cast<const DWORD*>(jp::rngTlsIndex)));
    if (record && !rngTlsMapped)
        rngTlsMapped = record == reinterpret_cast<RngLookup>(jp::rngTlsLookup)(0);
    SetLastError(lastError);
    return rngTlsMapped ? record : nullptr;
}

// Diagnostic constant-RNG mode: reset the thread's rand state so the phase that
// is about to run starts from a fixed seed. Called once per stochastic phase so
// each phase depends only on itself, never on how many draws earlier phases made.
void ReseedConstantRng() {
    if (!jp::Read(report->constantRng))
        return;
    if (auto* record = RngRecord()) {
        const auto seed = jp::constantRngSeed;
        std::memcpy(record + jp::rngSeedOffset, &seed, sizeof seed);
        InterlockedIncrement(&report->rngReseeds);
    }
}

void ReadRng(jp::WorldDiagnostic& sample) {    if (const auto record = RngRecord()) {
        sample.rngSeed = ReadField<DWORD>(record, jp::rngSeedOffset);
        sample.rngValid = 1;
    }
}

void FinishFrameRngTrace(const jp::WorldDiagnostic& sample) {
    auto& trace = report->playbackRng;
    trace.endSeed = sample.rngSeed;
    trace.endSeedValid = sample.rngValid != 0;
    trace.ended = true;
}

void BeginStepRngTrace() {
    jp::WorldDiagnostic entry{};
    ReadRng(entry);
    if (entry.rngValid && jp::Read(report->rngTraceInstalled)) {
        controlFrame.rngStepBefore = entry.rngSeed;
        expectedStepSeed = entry.rngSeed;
        controlFrame.rngChainMatched = true;
        if (report->controlTraceRng) {
            report->playbackRng.startSeed = entry.rngSeed;
            report->playbackRng.started = true;
        }
        InterlockedExchange(&report->rngTraceActive, jp::RngTraceStep);
    }
}

void EndStepRngTrace() {
    if (InterlockedCompareExchange(&report->rngTraceActive, jp::RngTraceOff,
                                   jp::RngTraceStep) != jp::RngTraceStep)
        return;
    jp::WorldDiagnostic exit{};
    ReadRng(exit);
    controlFrame.rngStepAfter = exit.rngSeed;
    controlFrame.rngStepValid = exit.rngValid != 0;
    controlFrame.rngChainMatched &= exit.rngSeed == expectedStepSeed;
    if (report->controlTraceRng)
        FinishFrameRngTrace(exit);
}

void BeginPlaybackRngTrace(unsigned frame, const jp::WorldDiagnostic& sample) {
    auto& trace = report->playbackRng;
    const bool firstMismatch = report->traceFirstRngMismatch;
    const bool requested = firstMismatch ? !report->foundRngMismatch : trace.frame == frame;
    if (requested && sample.rngValid && jp::Read(report->rngTraceInstalled) &&
        jp::Read(report->command) == jp::Playback) {
        if (firstMismatch) {
            trace = {};
            trace.frame = frame;
        }
        trace.startSeed = sample.rngSeed;
        trace.started = true;
        InterlockedExchange(&report->rngTraceActive, jp::RngTracePlayback);
    }
}

void MarkRngWorld(const jp::WorldDiagnostic& sample) {
    auto& trace = report->playbackRng;
    trace.worldSeed = sample.rngSeed;
    trace.worldSeedValid = sample.rngValid != 0;
    trace.beforeWorldCount = trace.count;
    trace.beforeWorldDropped = trace.dropped;
    trace.reachedWorld = true;
}

void CancelPlaybackRngTrace() {
    InterlockedCompareExchange(&report->rngTraceActive, jp::RngTraceOff, jp::RngTracePlayback);
}

jp::WorldDiagnostic ReadWorldDiagnostic(const BYTE* player, const BYTE* vehicle) {
    jp::WorldDiagnostic sample{};
    ReadRng(sample);
    const auto center = vehicle ? vehicle : player;
    sample.pedestrians = ReadPedestrians(*reinterpret_cast<const Pool* const*>(jp::pedestrianPoolPointer),
                                        player, center);
    const auto pool = *reinterpret_cast<const Pool* const*>(jp::vehiclePoolPointer);
    if (!pool || !pool->entries || !pool->flags || pool->size < 1 || pool->size > 1024)
        return sample;

    sample.trafficHash = diagnosticHashBasis;
    sample.nearestDistanceSquared = nearbyDistanceSquared;
    const auto x = ReadField<float>(center, 0x34);
    const auto y = ReadField<float>(center, 0x38);
    const auto z = ReadField<float>(center, 0x3C);
    for (int slot = 0; slot < pool->size; ++slot) {
        auto entry = pool->entries + slot * jp::vehicleStride;
        if ((pool->flags[slot] & 0x80) || entry == vehicle || (entry[0x50] & 7) != 2)
            continue;
        const auto dx = ReadField<float>(entry, 0x34) - x;
        const auto dy = ReadField<float>(entry, 0x38) - y;
        const auto dz = ReadField<float>(entry, 0x3C) - z;
        const auto distanceSquared = dx * dx + dy * dy + dz * dz;
        if (!(distanceSquared <= nearbyDistanceSquared))
            continue;
        const auto handle = (static_cast<DWORD>(slot) << 8) | pool->flags[slot];
        const auto model = ReadField<WORD>(entry, 0x5C);
        ++sample.nearbyVehicles;
        AddHash(sample.trafficHash, handle);
        AddHash(sample.trafficHash, model);
        AddHash(sample.trafficHash, entry[0x50]);
        for (auto offset : {0x34u, 0x38u, 0x3Cu, 0x70u, 0x74u, 0x78u})
            AddHash(sample.trafficHash, ReadField<DWORD>(entry, offset));
        if (!sample.nearestModel || distanceSquared < sample.nearestDistanceSquared) {
            sample.nearestDistanceSquared = distanceSquared;
            sample.nearestVehicle = handle;
            sample.nearestModel = model;
        }
    }
    if (!vehicle || vehicle[0xE6] > 6)
        return sample;
    sample.contactHash = diagnosticHashBasis;
    sample.contactCount = vehicle[0xE6];
    AddHash(sample.contactHash, sample.contactCount);
    // Compare pointers to known vehicle slots by address. Never follow a contact pointer.
    for (DWORD i = 0; i < sample.contactCount; ++i) {
        const auto contact = ReadField<std::uintptr_t>(vehicle, 0xE8 + i * sizeof(void*));
        const auto poolStart = reinterpret_cast<std::uintptr_t>(pool->entries);
        const auto delta = contact - poolStart;
        const auto slot = delta / jp::vehicleStride;
        DWORD handle = 0;
        if (contact >= poolStart && delta % jp::vehicleStride == 0 &&
            slot < static_cast<unsigned>(pool->size) && !(pool->flags[slot] & 0x80)) {
            handle = ((static_cast<DWORD>(slot) << 8) | pool->flags[slot]) + 1;
            if (!sample.firstVehicleContact)
                sample.firstVehicleContact = handle;
        }
        AddHash(sample.contactHash, handle);
    }
    return sample;
}

void TransferInput(jp::InputStates& input, bool restore = false) {
    auto transfer = [restore](auto& buffer, DWORD address, bool mouse = false) {
        const auto game = reinterpret_cast<BYTE*>(address);
        if (mouse) {
            if (restore) {
                std::memcpy(game, buffer.data(), 7);
                std::memcpy(game + 8, buffer.data() + 7, 8);
            } else {
                std::memcpy(buffer.data(), game, 7);
                std::memcpy(buffer.data() + 7, game + 8, 8);
            }
        } else if (restore) {
            std::memcpy(game, buffer.data(), buffer.size());
        } else {
            std::memcpy(buffer.data(), game, buffer.size());
        }
    };
    transfer(input.keyboardOld, jp::keyboardOld);
    transfer(input.keyboardNew, jp::keyboardNew);
    transfer(input.mouseOld, jp::mouseOld, true);
    transfer(input.mouseNew, jp::mouseNew, true);
    transfer(input.controllerOld, jp::controllerOld);
    transfer(input.controllerNew, jp::controllerNew);
}

// Dump-only: follows the ped clump -> atomic -> geometry chain and records a raw
// window of each geometry header. No writes, so a wrong layout guess cannot
// damage live state. Only the first call records, so the data reflects the state
// right after the provider's load.
void FillSkinDump() {
    if (report->skinScanModels)
        return;
    const auto readable = [](DWORD address, DWORD size) {
        return (address >= 0x30000000 && address + size > address && address + size <= 0x34000000) ||
               (address >= 0x680000 && address + size > address && address + size <= 0xA0E000);
    };
    const auto rd = [&](DWORD address, DWORD size) -> DWORD {
        return readable(address, size) ? *reinterpret_cast<const DWORD*>(address) : 0;
    };
    unsigned found = 0;
    for (DWORD id = 0; id < 130 && found < jp::skinDumpEntries; ++id) {
        const auto model = rd(jp::modelInfoTable + id * 4, 4);
        if (!readable(model, 44) || rd(model, 4) != 0x6953E4)
            continue;
        const auto clump = rd(model + 40, 4);
        if (!readable(clump, 12) || (rd(clump, 4) & 255) != 2)
            continue;
        DWORD link = rd(clump + 8, 4);
        for (unsigned atom = 0; atom < 8 && link >= 0x40 && link != clump + 8; ++atom) {
            const auto entry = link - 0x40;
            if (!readable(entry, 68) || (rd(entry, 4) & 255) != 1)
                break;
            const auto geometry = rd(entry + 24, 4);
            link = rd(entry + 64, 4);
            if (!readable(geometry, jp::skinDumpWords * 4) || (rd(geometry, 4) & 255) != 8)
                continue;
            auto& out = report->skinDump[found];
            out.model = model;
            out.clump = clump;
            out.geometry = geometry;
            out.anomaly = 0;
            for (unsigned word = 0; word < jp::skinDumpWords; ++word) {
                out.words[word] = rd(geometry + word * 4, 4);
                // A remapped graphics pointer read as a float is tiny (~1e-32
                // for 0x0B.. ~1e-10 for 0x30..), while real geometry floats are
                // >= ~1e-3. The address test keeps small integers in the
                // geometry header from being mistaken for pointers.
                if (out.words[word] >= 0x00400000 && out.words[word] < 0x60000000) {
                    float value;
                    std::memcpy(&value, &out.words[word], sizeof value);
                    if (value != 0.0f && std::isfinite(value) && std::fabs(value) < 1.0e-6f) {
                        if (out.anomaly < std::size(out.anomalyIndex)) {
                            out.anomalyIndex[out.anomaly] = word;
                            out.anomalyValue[out.anomaly] = out.words[word];
                        }
                        ++out.anomaly;
                    }
                }
            }
            ++report->skinScanModels;
            // RpMaterialList begins with the material array pointer and a small
            // material count. Dump the head of each candidate so the layout can
            // be confirmed before any restore touches texture pointers.
            constexpr unsigned probeIndex[3] = {20, 21, 22};
            for (unsigned candidate = 0; candidate < 3; ++candidate) {
                const DWORD pointer = out.words[probeIndex[candidate]];
                for (unsigned word = 0; word < 8; ++word)
                    out.probe[candidate][word] = rd(pointer + word * 4, 4);
            }
            // RpMaterialList is { RpMaterial **materials; int count; int space; }.
            // It sits inline at geometry+0x64 for the models seen so far.
            const DWORD inlineList = geometry + 0x64;
            for (unsigned word = 0; word < 8; ++word)
                out.inline64[word] = rd(inlineList + word * 4, 4);
            const DWORD materials = out.inline64[0];
            const DWORD firstMaterial = rd(materials, 4);
            for (unsigned word = 0; word < 8; ++word)
                out.mat0[word] = rd(firstMaterial + word * 4, 4);
            DWORD texture = 0;
            for (unsigned word = 0; word < 8 && !texture; ++word) {
                const DWORD value = out.mat0[word];
                if (value >= 0x30000000 && value < 0x34000000)
                    texture = value;
            }
            for (unsigned word = 0; word < 8; ++word)
                out.tex0[word] = texture ? rd(texture + word * 4, 4) : 0;
            if (out.anomaly && found < jp::skinDumpEntries)
                ++found;
        }
    }
    report->skinDumpCount = found;
}

// Dump-only: scan the live data/bss range for CPool-shaped records so the ped and
// vehicle pools can be identified from real memory instead of guessed constants.
// Every read goes through VirtualQuery so an unmapped or uncommitted page cannot
// fault the game.
void FillPoolDump() {
    if (report->poolDumpCount)
        return;
    struct Reader {
        DWORD base = 0, size = 0;
        bool operator()(DWORD address, DWORD& out) {
            if (address < base || address + sizeof(DWORD) > base + size) {
                MEMORY_BASIC_INFORMATION info{};
                if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof info))
                    return false;
                if (info.State != MEM_COMMIT || (info.Protect & (PAGE_NOACCESS | PAGE_GUARD)))
                    return false;
                base = reinterpret_cast<DWORD>(info.BaseAddress);
                size = static_cast<DWORD>(info.RegionSize);
                if (address < base || address + sizeof(DWORD) > base + size)
                    return false;
            }
            out = *reinterpret_cast<const DWORD*>(address);
            return true;
        }
    } read;
    const auto image = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
    DWORD imageEnd = 0xA0E000;
    if (image) {
        const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
        const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
        if (pe->FileHeader.Machine == IMAGE_FILE_MACHINE_I386)
            imageEnd = jp::imageBase + pe->OptionalHeader.SizeOfImage;
    }
    unsigned found = 0;
    for (DWORD global = 0x680000; global + 16 <= imageEnd && found < jp::poolDumpLimit; global += 4) {
        DWORD pool, entries, flags, size;
        if (!read(global, pool) || pool < 0x30000000 || pool >= 0x40000000)
            continue;
        if (!read(pool, entries) || !read(pool + 4, flags) || !read(pool + 8, size))
            continue;
        if (entries < 0x30000000 || entries >= 0x40000000 || flags < 0x30000000 || flags >= 0x40000000)
            continue;
        if (size < 8 || size > 0x20000)
            continue;
        bool bitmap = true;
        for (unsigned i = 0; i < 32 && bitmap; ++i) {
            DWORD word;
            if (!read(flags + i * 4, word)) { bitmap = false; break; }
            for (unsigned b = 0; b < 4; ++b)
                if (((word >> (b * 8)) & 0xFF) > 1) { bitmap = false; break; }
        }
        if (!bitmap)
            continue;
        auto& out = report->poolDump[found];
        out.global = global;
        out.pool = pool;
        out.entries = entries;
        out.flags = flags;
        out.size = size;
        ++found;
    }
    report->poolDumpCount = found;
}

bool ApplyCheckpoint(const jp::ControlRestore& restore, jp::ControlBoundary& boundary, BYTE* rngRecord,
                     volatile LONG* diskPosition) {
    if (boundary.timerFrame != restore.timerFrame || boundary.milliseconds != restore.milliseconds ||
        boundary.worldCalls != restore.worldCalls)
        return false;
    if (restore.checkGameplayDigest &&
        (!boundary.gameplayDigestValid || boundary.gameplayDigest != restore.gameplayDigest))
        return false;
    if (restore.restoreRng && (boundary.input != restore.input || !rngRecord ||
        ReadField<DWORD>(rngRecord, jp::rngSeedOffset) != restore.liveSeed))
        return false;
    const auto matchesPool = [](DWORD global, const auto& saved) {
        const auto* live = ReadGlobal<const Pool*>(global);
        return reinterpret_cast<DWORD>(live) == saved.pool &&
               reinterpret_cast<DWORD>(live->entries) == saved.entries &&
               reinterpret_cast<DWORD>(live->flags) == saved.flags &&
               live->size == static_cast<int>(saved.bytes.size());
    };
    const bool restoreSectorFlags = restore.sectorNodes.pool != 0;
    if (restoreSectorFlags &&
        (!matchesPool(jp::sectorNodePoolPointer, restore.sectorNodes) ||
         !matchesPool(jp::sectorEntryPoolPointer, restore.sectorEntries)))
        return false;
    // JP's pedestrian search reads packed 16-bit indices and flags out of this
    // table. They can look like graphics pointers to the provider's remapper.
    constexpr BYTE readPathLink[]{0x0F, 0xB7, 0x94, 0x43, 0x80, 0xA9, 0x03, 0x00};
    constexpr BYTE loadPathFind[]{0xB9, 0x6C, 0x3E, 0x9B, 0x00};
    constexpr BYTE readStreamingState[]{0x80, 0xBE, 0xE0, 0xAD, 0x94, 0x00, 0x02};
    constexpr BYTE readPathNodeIndex[]{0x0F, 0xBF, 0x56, 0x0C};
    if (restore.restorePathConnections &&
        (std::memcmp(reinterpret_cast<const void*>(0x437FED), readPathLink, sizeof readPathLink) ||
         std::memcmp(reinterpret_cast<const void*>(0x53BB6F), loadPathFind, sizeof loadPathFind) ||
         std::memcmp(reinterpret_cast<const void*>(0x439605), readPathNodeIndex, sizeof readPathNodeIndex) ||
         std::memcmp(reinterpret_cast<const void*>(0x40BD9A), readStreamingState, sizeof readStreamingState)))
        return false;
    if (restore.restoreCdLastSector) {
        const auto expected = static_cast<LONG>(restore.liveCdLastSector);
        // Only replace the scheduler's seek hint if it still matches the post-load sample.
        if (!diskPosition || InterlockedCompareExchange(diskPosition, static_cast<LONG>(restore.savedCdLastSector),
                                                        expected) != expected)
            return false;
        boundary.cdLastSector = restore.savedCdLastSector;
    }
    if (restore.restoreRng) {
        // Only the value captured at this checkpoint is written, before allowing another idle call.
        std::memcpy(rngRecord + jp::rngSeedOffset, &restore.savedSeed, sizeof restore.savedSeed);
        boundary.rngValid = 1;
        boundary.rngSeed = ReadField<DWORD>(rngRecord, jp::rngSeedOffset);
    }
    if (restoreSectorFlags) {
        const auto restoreFlags = [](const auto& saved) {
            auto* flags = reinterpret_cast<BYTE*>(saved.flags);
            unsigned changed = 0;
            for (size_t i = 0; i < saved.bytes.size(); ++i)
                changed += flags[i] != saved.bytes[i];
            std::memcpy(flags, saved.bytes.data(), saved.bytes.size());
            return changed;
        };
        const auto nodesChanged = restoreFlags(restore.sectorNodes);
        report->checkpointSectorFlagsRestored = nodesChanged + restoreFlags(restore.sectorEntries);
    }
    if (restore.restorePathConnections) {
        auto* connections = reinterpret_cast<WORD*>(jp::pathConnections);
        const auto& saved = restore.pathConnections;
        unsigned changed = 0;
        for (unsigned i = 0; i < saved.size(); ++i)
            changed += connections[i] != saved[i];
        std::memcpy(connections, saved.data(), sizeof saved);
        report->checkpointPathLinksRestored = changed;
        changed = 0;
        for (unsigned i = 0; i < restore.pathNodeFirstLinks.size(); ++i) {
            auto* index = reinterpret_cast<WORD*>(jp::pathNodeTable + i * jp::pathNodeStride +
                                                  jp::pathNodeFirstLinkOffset);
            const auto savedIndex = restore.pathNodeFirstLinks[i];
            if (*index != savedIndex) {
                *index = savedIndex;
                ++changed;
            }
        }
        report->checkpointPathNodeIndicesRestored = changed;
        // State, flags and the next IMG ID are packed data, even when all
        // four bytes happen to equal a graphics object's address.
        changed = 0;
        for (unsigned i = 0; i < restore.streamingInfoStates.size(); ++i) {
            auto* word = reinterpret_cast<DWORD*>(jp::streamingInfoBase + i * jp::streamingInfoStride +
                                                  jp::streamingInfoStateOffset);
            const auto savedState = restore.streamingInfoStates[i];
            if (*word != savedState) {
                *word = savedState;
                ++changed;
            }
        }
        report->checkpointStreamingStatesRestored = changed;
        // The vehicle transmission gears and static floats are numeric data, never
        // pointers. Restore the verified snapshot's bits so the provider's remap
        // cannot leave a gear shift threshold rewritten as a re-created graphics
        // object address (Cop Land checkpoint 59,515).
        changed = 0;
        for (unsigned v = 0; v < restore.transmissionWords.size(); ++v) {
            for (unsigned i = 0; i < restore.transmissionWords[v].size(); ++i) {
                auto* word = reinterpret_cast<DWORD*>(jp::transmissionArrayBase +
                                                      v * jp::transmissionArrayStride + i * sizeof(DWORD));
                const auto savedWord = restore.transmissionWords[v][i];
                if (*word != savedWord) {
                    *word = savedWord;
                    ++changed;
                }
            }
        }
        report->checkpointTransmissionWordsRestored = changed;
    }
    unsigned assetChanged = 0, assetSkipped = 0;
    // Resolve this at restore time so the message-hook DLL retains its retail
    // attachment imports, even on installations with app compatibility shims.
    const auto queryRegion = restore.assetWordCount ? reinterpret_cast<decltype(&VirtualQuery)>(
        GetProcAddress(GetModuleHandleW(L"kernel32.dll"), "VirtualQuery")) : nullptr;
    const auto writableWord = [queryRegion](DWORD address) {
        MEMORY_BASIC_INFORMATION region{};
        return queryRegion && queryRegion(reinterpret_cast<const void*>(address), &region, sizeof region) &&
               region.State == MEM_COMMIT && region.Protect == PAGE_READWRITE &&
               static_cast<std::uint64_t>(address) + sizeof(DWORD) <=
                   reinterpret_cast<std::uintptr_t>(region.BaseAddress) +
                       static_cast<std::uint64_t>(region.RegionSize);
    };
    for (unsigned i = 0; i < restore.assetWordCount && i < restore.assetWords.size(); ++i) {
        const auto& asset = restore.assetWords[i];
        // Only restore data still owned by the same mesh or animation record.
        if (!writableWord(asset.ownerField) || !writableWord(asset.address) ||
            ReadGlobal<DWORD>(asset.ownerField) != asset.array) {
            ++assetSkipped;
            continue;
        }
        auto* word = reinterpret_cast<DWORD*>(asset.address);
        if (*word != asset.value) {
            *word = asset.value;
            ++assetChanged;
        }
    }
    report->checkpointAssetWordsRestored = assetChanged;
    report->checkpointAssetWordsSkipped = assetSkipped;
    unsigned entityChanged = 0;
    for (unsigned i = 0; i < restore.entityWordCount && i < restore.entityWords.size(); ++i) {
        const auto& entity = restore.entityWords[i];
        if (!writableWord(entity.address))
            continue;
        auto* word = reinterpret_cast<DWORD*>(entity.address);
        if (*word != entity.value) {
            *word = entity.value;
            ++entityChanged;
        }
    }
    report->checkpointEntityWordsRestored = entityChanged;
    // Structural float restore. Only fires when the snapshot holds a plausible
    // float and the live word came out pointer-shaped, which cannot happen
    // legitimately because load starts from the snapshot itself.
    unsigned floatChanged = 0;
    {
        const auto& floats = report->floatRestore;
        for (unsigned i = 0; i < floats.count && i < jp::floatWordLimit; ++i) {
            if (!writableWord(floats.address[i]))
                continue;
            auto* word = reinterpret_cast<DWORD*>(floats.address[i]);
            const DWORD live = *word;
            if (live == floats.value[i] || live < 0x00400000 || live >= 0x60000000)
                continue;
            const auto value = std::bit_cast<float>(live);
            if (!std::isfinite(value) || value == 0.0f || std::fabs(value) >= 1.0e-6f)
                continue;
            *word = floats.value[i];
            ++floatChanged;
        }
    }
    report->checkpointFloatWordsRestored = floatChanged;
    for (unsigned i = 0; i < jp::checkpointLiveScanCount; ++i)
        report->checkpointLiveScan[i] = ReadGlobal<DWORD>(jp::checkpointLiveScanWords[i]);
    FillSkinDump();
    FillPoolDump();
    boundary.cursor = restore.cursor;
    boundary.clockRemainder = restore.clockRemainder;
    return true;
}

const BYTE* GetPlayer() {
    using FindPlayer = const BYTE* (__cdecl*)();
    return reinterpret_cast<FindPlayer>(jp::playerLookup.target)();
}

const BYTE* GetPlayerWanted() {
    const auto* player = GetPlayer();
    return player ? ReadField<const BYTE*>(player, 0x5F4) : nullptr;
}

jp::WantedState ReadWanted(const BYTE* wanted) {
    return wanted ? jp::WantedState{ReadField<LONG>(wanted, 0x20), ReadField<LONG>(wanted, 0)} : jp::WantedState{};
}

constexpr DWORD updateWantedLevel = 0x4D1A80;
constexpr DWORD wantedUpdateSites[]{0x4D12EA, 0x4D18FF, 0x4D1A14, 0x4D1C4E};
constexpr DWORD reportCrimeNow = 0x4D0F80;
constexpr DWORD reportCrimeSites[]{0x4D1A4E, 0x4D1C92};
unsigned wantedHookMask, crimeHookMask;
thread_local jp::WantedStep* activeWantedStep;
struct CrimeContext { DWORD site; LONG type; };
thread_local CrimeContext activeCrime;

void __fastcall UpdateWantedLevel(BYTE* wanted, void*) {
    const auto update = reinterpret_cast<void (__thiscall*)(BYTE*)>(updateWantedLevel);
    auto* trace = activeWantedStep;
    if (!trace || wanted != GetPlayerWanted()) {
        update(wanted);
        return;
    }
    const auto before = ReadWanted(wanted);
    update(wanted);
    const auto after = ReadWanted(wanted);
    if (before == after)
        return;
    if (trace->count >= std::size(trace->changes)) {
        ++trace->dropped;
        return;
    }
    trace->changes[trace->count++] = {reinterpret_cast<DWORD>(_ReturnAddress()) - 5,
                                     ReadGlobal<DWORD>(jp::gameClock), activeCrime.site, activeCrime.type,
                                     before, after, trace->reachedWorld};
}

void __fastcall ReportCrimeNow(BYTE* wanted, void*, LONG crimeType, const void* position, bool policeIgnore) {
    const auto call = reinterpret_cast<void (__thiscall*)(BYTE*, LONG, const void*, bool)>(reportCrimeNow);
    if (!activeWantedStep) {
        call(wanted, crimeType, position, policeIgnore);
        return;
    }
    const auto previous = activeCrime;
    activeCrime = {reinterpret_cast<DWORD>(_ReturnAddress()) - 5, crimeType};
    call(wanted, crimeType, position, policeIgnore);
    activeCrime = previous;
}

constexpr jp::CallSite missionAudioLoad{0x45AEDB, 0x5F9400};
constexpr jp::CallSite missionAudioLoaded{0x45AF08, 0x5F93E0};
constexpr jp::CallSite missionAudioPlay{0x45AF47, 0x5F9390};
constexpr jp::CallSite missionAudioFinished{0x45AF74, 0x5F9370};
constexpr jp::CallSite missionAudioClear{0x6088FD, 0x5F9350};
constexpr jp::CallSite missionAudioStreamStart{0x5DA600, 0x5D5FA0};
constexpr jp::CallSite missionAudioStreamPlaying{0x5DA6F6, 0x5D58A0};
constexpr DWORD missionAudioStreamHandles = 0x975670;
constexpr DWORD missionAudioManager = 0x78A720, missionAudioIdOffset = 0x551C, missionAudioStateOffset = 0x5526;
constexpr DWORD missionAudioLabelTable = 0x6AD580, missionAudioLabelCount = 1121;
constexpr DWORD emptyMissionAudioId = 0x26D6;
constexpr DWORD restartableMissionSongId = 0x2B2; // ROK2_01 uses its own retail completion path.
thread_local jp::MissionAudioStep* activeMissionAudio;
thread_local const jp::MissionAudioStep* expectedMissionAudio;
thread_local std::array<jp::MissionAudioClockSlot, 2> missionAudioClocks;
thread_local DWORD missionAudioFrame;
thread_local bool trackMissionAudioClock;
thread_local bool authoringDialogue;
thread_local std::array<void*, 3> pausedDialogueStreams;
thread_local ULONGLONG dialogueAudioUntil;
constexpr jp::CallSite engineChannelUsed{0x5F0D32, 0x5D61E0};
thread_local jp::EngineAudioStep* activeEngineAudio;
thread_local const jp::EngineAudioStep* expectedEngineAudio;

BYTE __fastcall QueryEngineChannel(void* audio, void*, DWORD channel) {
    using Query = BYTE (__thiscall*)(void*, DWORD);
    const auto live = reinterpret_cast<Query>(engineChannelUsed.target)(audio, channel);
    return activeEngineAudio ? activeEngineAudio->Observe(channel, live, expectedEngineAudio) : live;
}

void* DialogueStream(unsigned channel) {
    return ReadGlobal<void*>(missionAudioStreamHandles + channel * sizeof(DWORD));
}

using DialogueStreamPosition = void (WINAPI*)(void*, LONG*, LONG*);

DialogueStreamPosition GetDialogueStreamPosition() {
    return reinterpret_cast<DialogueStreamPosition>(GetProcAddress(GetModuleHandleW(L"mss32.dll"),
        "_AIL_stream_ms_position@12"));
}

const char* MissionAudioLabel(DWORD id) {
    if (id < 103 || id > 1223)
        return nullptr;
    for (DWORD i = 0; i < missionAudioLabelCount; ++i) {
        if (ReadGlobal<DWORD>(missionAudioLabelTable + i * 8 + 4) != id)
            continue;
        const auto name = ReadGlobal<DWORD>(missionAudioLabelTable + i * 8);
        if (name >= 0x681000 && name <= 0x6DCB20 - 9)
            return reinterpret_cast<const char*>(name);
        break;
    }
    return nullptr;
}

void UpdateDialogueStreamPause(bool freeze) {
    if (!freeze && std::none_of(pausedDialogueStreams.begin(), pausedDialogueStreams.end(),
        [](const void* stream) { return stream != nullptr; }))
        return;
    using StreamStatus = LONG (WINAPI*)(void*);
    using PauseStream = void (WINAPI*)(void*, LONG);
    const auto miles = GetModuleHandleW(L"mss32.dll");
    if (!miles)
        return;
    static const auto status = reinterpret_cast<StreamStatus>(GetProcAddress(miles, "_AIL_stream_status@4"));
    static const auto pause = reinterpret_cast<PauseStream>(GetProcAddress(miles, "_AIL_pause_stream@8"));
    if (!status || !pause)
        return;
    const bool cutscene = ReadGlobal<BYTE>(jp::cutsceneRunning) || ReadGlobal<BYTE>(jp::cutsceneWorld);
    for (unsigned channel = 0; channel < pausedDialogueStreams.size(); ++channel) {
        auto* stream = DialogueStream(channel);
        auto& parked = pausedDialogueStreams[channel];
        if (parked != stream)
            parked = nullptr;
        if (!stream)
            continue;
        if (freeze && !parked && (channel != 0 || cutscene) && status(stream) == 4) {
            pause(stream, 1);
            parked = stream;
        } else if (!freeze && parked) {
            pause(parked, 0);
            parked = nullptr;
        }
    }
}

void ParkRestoredDialogueStreams() {
    // The provider reopens a paused stream at its saved position without starting it.
    // Resume it on the next update only when the restored game says it was in progress.
    pausedDialogueStreams = {};
    UpdateDialogueStreamPause(true);
    const auto position = GetDialogueStreamPosition();
    if (!position)
        return;
    const bool cutscene = ReadGlobal<BYTE>(jp::cutsceneRunning) || ReadGlobal<BYTE>(jp::cutsceneWorld);
    for (unsigned channel = 0; channel < pausedDialogueStreams.size(); ++channel) {
        auto* stream = DialogueStream(channel);
        const bool inProgress = channel == 0 ? cutscene :
            ReadGlobal<BYTE>(missionAudioManager + missionAudioStateOffset + channel - 1) == 1;
        if (!stream || !inProgress)
            continue;
        LONG total = 0, played = -1;
        position(stream, &total, &played);
        if (played >= 0 && played < total) {
            pausedDialogueStreams[channel] = stream;
            if (channel != 0 &&
                ReadGlobal<DWORD>(missionAudioManager + missionAudioIdOffset + (channel - 1) * 4) != restartableMissionSongId) {
                // Legacy checkpoints may predate timing for a line already in progress.
                // Resume with the remaining audio that the provider actually captured.
                auto& clock = missionAudioClocks[channel - 1];
                if (!clock.started) {
                    clock.finishAfter = jp::FramesForGameMilliseconds(static_cast<DWORD>(total - played)) + 1;
                    clock.Start(static_cast<DWORD>(jp::Read(report->controlCursor)));
                }
            }
        }
    }
}

void __fastcall StartMissionAudioStream(const BYTE* audio, void*, DWORD channel) {
    using Start = void (__thiscall*)(const BYTE*, DWORD);
    reinterpret_cast<Start>(missionAudioStreamStart.target)(audio, channel);
    if (trackMissionAudioClock && channel > 0 && channel <= missionAudioClocks.size() && audio[0x56] &&
        DialogueStream(channel)) {
        const auto slot = channel - 1;
        auto& clock = missionAudioClocks[slot];
        // Some loads come from the engine instead of the traced script call site.
        if (report->missionAudioClock.pauseStreams) {
            const auto id = ReadGlobal<DWORD>(missionAudioManager + missionAudioIdOffset + slot * 4);
            const auto* clip = MissionAudioLabel(id);
            clock = {clip && id != restartableMissionSongId ? report->missionAudioClock.FinishAfter(clip) : 0};
        }
        clock.Start(missionAudioFrame);
    }
}

BYTE __fastcall MissionAudioStreamPlaying(void* audio, void*, DWORD channel) {
    using Query = BYTE (__thiscall*)(void*, DWORD);
    const auto live = reinterpret_cast<Query>(missionAudioStreamPlaying.target)(audio, channel);
    if (authoringDialogue && channel > 0 && channel <= missionAudioClocks.size() &&
        ReadGlobal<DWORD>(missionAudioManager + missionAudioIdOffset + (channel - 1) * 4) != restartableMissionSongId) {
        const auto sample = missionAudioClocks[channel - 1].Sample(missionAudioFrame);
        // Keep retail from clearing the stream, slot ID and ducking state on a wall-clock EOF.
        // The script polls before service on ordinary updates.
        if (sample.finishAfter && sample.elapsed < sample.finishAfter)
            return 1;
        if (sample.Finished())
            return 0;
    }
    return live;
}

BYTE TraceMissionAudio(jp::MissionAudioAction action, DWORD slot, BYTE result = 0, const char* clip = nullptr) {
    auto* step = activeMissionAudio;
    if (!step && (!trackMissionAudioClock || (action != jp::MissionAudioAction::Load &&
                  action != jp::MissionAudioAction::Clear)))
        return result;
    jp::MissionAudioEvent event{step ? GetTickCount64() : 0, ReadGlobal<DWORD>(jp::gameClock), slot,
        action, result, result, {}, {}};
    if (clip)
        for (unsigned i = 0; i + 1 < std::size(event.clip) && clip[i]; ++i)
            event.clip[i] = clip[i];
    if (trackMissionAudioClock && slot < missionAudioClocks.size()) {
        auto& clock = missionAudioClocks[slot];
        if (action == jp::MissionAudioAction::Load || action == jp::MissionAudioAction::Clear)
            clock = {};
        if (action == jp::MissionAudioAction::Load) {
            clock.finishAfter = report->missionAudioClock.FinishAfter(event.clip.data());
        } else if (action == jp::MissionAudioAction::Finished) {
            event.clock = clock.Sample(missionAudioFrame);
            if (event.clock.finishAfter && controlStepping && !controlReplaying && !expectedMissionAudio)
                event.result = event.clock.Finished();
        }
    }
    if (!step)
        return event.result;
    if (step->count >= std::size(step->events)) {
        ++step->dropped;
        return event.result;
    }
    step->events[step->count++] = event;
    if (expectedMissionAudio && step->mismatch == jp::MissionAudioMismatch::None) {
        const auto* expected = step->count <= expectedMissionAudio->count ?
            &expectedMissionAudio->events[step->count - 1] : nullptr;
        step->mismatch = jp::ApplyMissionAudioResult(expected, step->events[step->count - 1]);
        if (step->mismatch != jp::MissionAudioMismatch::None)
            step->mismatchCall = step->count;
    }
    return step->events[step->count - 1].result;
}

void __fastcall LoadMissionAudio(void* audio, void*, DWORD slot, const char* clip) {
    reinterpret_cast<void (__thiscall*)(void*, DWORD, const char*)>(missionAudioLoad.target)(audio, slot, clip);
    TraceMissionAudio(jp::MissionAudioAction::Load, slot, 0, clip);
}

template<jp::MissionAudioAction action, DWORD target>
BYTE __fastcall QueryMissionAudio(void* audio, void*, DWORD slot) {
    const auto result = reinterpret_cast<BYTE (__thiscall*)(void*, DWORD)>(target)(audio, slot);
    return TraceMissionAudio(action, slot, result);
}

template<jp::MissionAudioAction action, DWORD target>
void __fastcall ChangeMissionAudio(void* audio, void*, DWORD slot) {
    reinterpret_cast<void (__thiscall*)(void*, DWORD)>(target)(audio, slot);
    TraceMissionAudio(action, slot);
}

const BYTE* GetOccupiedVehicle(const BYTE* player) {
    // Same in-vehicle flag and pointer tested by the JP FindPlayerVehicle.
    return player[0x3AC] ? ReadField<const BYTE*>(player, 0x3A8) : nullptr;
}

void ResetKeyboardQueue() {
    queuedKeyboardEvents = {};
    keyboardQueueOverflow = false;
}

void FeedKeyboardCheatCharacter(void* pad, std::uint8_t key) {
    using Handler = void (__thiscall*)(void*, char);
    reinterpret_cast<Handler>(jp::keyboardCheatInput.target)(pad, static_cast<char>(key));
}

void __fastcall KeyboardCheatCharacter(void* pad, void*, char key) {
    const auto command = jp::Read(report->command);
    if (command == jp::Playback || command == jp::RecordedStep || controlReplaying)
        return;
    if (jp::Read(report->controlActive) && jp::Read(report->controlRecordKeys) &&
        (command == jp::Freeze || command == jp::ClockStep) &&
        !*reinterpret_cast<const BYTE*>(jp::menuActive) && !*reinterpret_cast<const BYTE*>(jp::userPause) &&
        !*reinterpret_cast<const BYTE*>(jp::codePause)) {
        if (queuedKeyboardEvents.count < queuedKeyboardEvents.keys.size())
            queuedKeyboardEvents.keys[queuedKeyboardEvents.count++] = static_cast<std::uint8_t>(key);
        else
            keyboardQueueOverflow = true;
        return;
    }
    FeedKeyboardCheatCharacter(pad, static_cast<std::uint8_t>(key));
}

bool ApplyKeyboardEvents(const jp::KeyboardEvents& keyboard) {
    if (keyboard.count > keyboard.keys.size())
        return false;
    // The JP keyboard dispatcher uses pad 0 at the retail call site.
    auto* pad = reinterpret_cast<void*>(jp::controllerNew);
    for (unsigned i = 0; i < keyboard.count; ++i)
        FeedKeyboardCheatCharacter(pad, keyboard.keys[i]);
    return true;
}

bool OnFootMovementReady(const BYTE* player, DWORD pedState) {
    if (!jp::UsesOnFootMovement(pedState) || (player[0x14D] & 0x18) || ReadField<const void*>(player, 0x5A0))
        return false;
    const auto weaponCameraMode = ReadGlobal<WORD>(0x7E1D90);
    if (weaponCameraMode == 7 || weaponCameraMode == 8 || weaponCameraMode == 0x22 ||
        weaponCameraMode == 0x2D || weaponCameraMode == 0x2E)
        return false;
    constexpr DWORD findAnimation = 0x407990, animBlendClumpOffset = 0x9757A0;
    constexpr BYTE animationLookup[]{0x8B, 0x54, 0x24, 0x04, 0x53, 0x03, 0x15, 0xA0, 0x57, 0x97, 0};
    static const bool layoutMatches = std::memcmp(reinterpret_cast<const void*>(findAnimation),
                                                   animationLookup, sizeof animationLookup) == 0;
    const auto* clump = ReadField<const BYTE*>(player, 0x4C);
    const auto offset = ReadGlobal<LONG>(animBlendClumpOffset);
    if (!layoutMatches || !clump || offset <= 0 || !ReadField<const void*>(clump, static_cast<unsigned>(offset)))
        return false;
    using FindAnimation = const void* (__cdecl*)(const void*, unsigned);
    return !reinterpret_cast<FindAnimation>(findAnimation)(clump, 0x800);
}

jp::GameplayTelemetry ReadGameplayTelemetry(DWORD gameMs, WORD controlMask, bool cutsceneOnly) {
    jp::GameplayTelemetry sample{};
    sample.controlMask = controlMask;
    sample.cutsceneOnly = cutsceneOnly;
    sample.movement = jp::MovementState(controlMask, cutsceneOnly, false, false);
    const auto* player = GetPlayer();
    const auto* pedestrians = *reinterpret_cast<const Pool* const*>(jp::pedestrianPoolPointer);
    if (!OccupiesPoolSlot(pedestrians, player, jp::pedestrianStride))
        return sample;
    sample.valid = true;
    const auto* vehicle = GetOccupiedVehicle(player);
    const auto* vehicles = *reinterpret_cast<const Pool* const*>(jp::vehiclePoolPointer);
    if (!OccupiesPoolSlot(vehicles, vehicle, jp::vehicleStride))
        vehicle = nullptr;
    sample.inVehicle = player[0x3AC] != 0;
    sample.vehicleState = sample.inVehicle ? jp::VehicleState::Inside : jp::VehicleState::OnFoot;
    const auto pedState = ReadField<DWORD>(player, 0x244);
    if (pedState == 58)
        sample.vehicleState = jp::VehicleState::Entering;
    else if (pedState == 60)
        sample.vehicleState = jp::VehicleState::Exiting;
    const bool movementReady = !controlMask && !cutsceneOnly && ReadField<float>(player, 0x354) > 0.0f &&
        ((sample.vehicleState == jp::VehicleState::OnFoot && OnFootMovementReady(player, pedState)) ||
         (sample.vehicleState == jp::VehicleState::Inside && pedState == 50 && vehicle &&
          ReadField<const BYTE*>(vehicle, 0x1A8) == player));
    sample.movement = jp::MovementState(controlMask, cutsceneOnly, true, movementReady);
    if (vehicle)
        sample.vehicleModel = ReadField<WORD>(vehicle, 0x5C);
    constexpr float unitsPerSecond = 50.0f;
    const auto* physical = sample.inVehicle ? vehicle : player;
    if (physical) {
        sample.velocityValid = true;
        for (unsigned i = 0; i < sample.velocity.size(); ++i) {
            sample.velocity[i] = ReadField<float>(physical, 0x70 + i * sizeof(float)) * unitsPerSecond;
            sample.velocityValid &= std::isfinite(sample.velocity[i]);
        }
        if (!sample.velocityValid)
            sample.velocity = {};
    }

    const auto slot = player[0x504];
    if (slot >= 10)
        return sample;
    const auto* weapon = player + 0x408 + slot * 0x18;
    const auto type = ReadField<DWORD>(weapon, 0);
    const auto state = ReadField<DWORD>(weapon, 4);
    if (type > 36 || state > 3)
        return sample;
    auto& equipped = sample.weapon;
    equipped.slot = slot;
    equipped.type = static_cast<std::uint8_t>(type);
    equipped.state = static_cast<jp::WeaponState>(state + 1);
    equipped.loaded = ReadField<DWORD>(weapon, 8);
    equipped.total = ReadField<DWORD>(weapon, 0xC);
    if (equipped.state == jp::WeaponState::Reloading)
        equipped.reloadMs = jp::WeaponTimerRemaining(ReadField<DWORD>(weapon, 0x10), gameMs);
    return sample;
}

jp::SceneLighting ReadSceneLighting() {
    constexpr BYTE timecycleClock[]{0xA0, 0x4C, 0xDA, 0xA0, 0x00};
    constexpr BYTE weatherWetRoads[]{0xC7, 0x05, 0xAC, 0x3A, 0x9B, 0x00, 0x00, 0x00, 0x80, 0x3F};
    constexpr BYTE renderMotionBlur[]{0x8B, 0x81, 0xB0, 0x00, 0x00, 0x00};
    static const bool matches =
        std::memcmp(reinterpret_cast<const void*>(0x4CE380), timecycleClock, sizeof timecycleClock) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(0x57D6F3), weatherWetRoads, sizeof weatherWetRoads) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(0x46C150), renderMotionBlur, sizeof renderMotionBlur) == 0;
    if (!matches)
        return {};
    // CTimeCycle::Update (0x4CE380), its weather interpolation, and CWeather::Update (0x57D460).
    constexpr DWORD camera = 0x7E1690;
    return {ReadGlobal<BYTE>(0xA0DB7C), ReadGlobal<BYTE>(0xA0DBA4), ReadGlobal<WORD>(0xA0DA4C),
            ReadGlobal<short>(0xA0DABA), ReadGlobal<short>(0xA0DA3E),
            ReadGlobal<float>(0x9757E0), ReadGlobal<float>(0x9B3AAC),
            {ReadGlobal<DWORD>(0xA09EA8), ReadGlobal<DWORD>(0xA0CD80), ReadGlobal<DWORD>(0x975D24)},
            {ReadGlobal<DWORD>(0xA0A968), ReadGlobal<DWORD>(0x97C210), ReadGlobal<DWORD>(0x9B3E04)},
            ReadGlobal<DWORD>(0x9756B4), ReadGlobal<float>(0xA0CDD8),
            {ReadGlobal<DWORD>(camera + 0xAC), ReadGlobal<DWORD>(camera + 0xA8), ReadGlobal<DWORD>(camera + 0xA4)},
            ReadGlobal<DWORD>(camera + 0xB0), ReadGlobal<DWORD>(camera + 0xC0), ReadGlobal<DWORD>(camera + 0xC4),
            ReadGlobal<DWORD>(0x97239C) != 0, true};
}

void ReadGameplay(jp::GameplayState& state, const BYTE* player, const BYTE* vehicle);

LONG RebaseCheckpointDirectory() {
    constexpr DWORD initializeDirectory = 0x48E4F0;
    constexpr DWORD setDirectory = 0x48E420;
    constexpr DWORD rootAddress = 0x689D48, directoryAddress = 0x7F6C20;
    constexpr std::size_t capacity = 128;
    constexpr BYTE initBytes[]{0x68, 0x80, 0, 0, 0, 0x68, 0x48, 0x9D, 0x68, 0};
    constexpr BYTE setBytes[]{0x56, 0x57, 0x68, 0x48, 0x9D, 0x68, 0, 0x68, 0x20, 0x6C, 0x7F, 0};
    if (std::memcmp(reinterpret_cast<const void*>(initializeDirectory), initBytes, sizeof initBytes) ||
        std::memcmp(reinterpret_cast<const void*>(setDirectory), setBytes, sizeof setBytes))
        return -1;

    char executable[MAX_PATH]{};
    const auto length = GetModuleFileNameA(nullptr, executable, MAX_PATH);
    if (!length || length == MAX_PATH)
        return -1;
    char* end = std::strrchr(executable, '\\');
    if (!end)
        return -1;
    *++end = '\0';
    const std::size_t localLength = end - executable;
    auto* root = reinterpret_cast<char*>(rootAddress);
    const auto* directory = reinterpret_cast<const char*>(directoryAddress);
    const auto rootLength = strnlen_s(root, capacity);
    const auto directoryLength = strnlen_s(directory, capacity);
    if (rootLength == localLength && !_strnicmp(root, executable, localLength))
        return 2;
    if (!rootLength || rootLength == capacity || directoryLength == capacity || directoryLength < rootLength ||
        root[rootLength - 1] != '\\' || _strnicmp(root, directory, rootLength))
        return -1;
    const std::string_view relative(directory + rootLength, directoryLength - rootLength);
    if (relative.find_first_of(":/") != std::string_view::npos || relative.starts_with('\\') ||
        relative.find("..") != std::string_view::npos || localLength + relative.size() + 1 >= capacity)
        return -1;

    char localDirectory[capacity]{};
    std::memcpy(localDirectory, executable, localLength);
    std::memcpy(localDirectory + localLength, relative.data(), relative.size());
    if (!SetCurrentDirectoryA(localDirectory))
        return -1;

    // Preserve the restored relative directory inside this installation.
    char subdirectory[capacity]{};
    std::memcpy(subdirectory, relative.data(), relative.size());
    std::memcpy(root, executable, localLength + 1);
    reinterpret_cast<void (__cdecl*)(const char*)>(setDirectory)(subdirectory);
    return 1;
}

void ReadScripts(jp::MemoryTelemetry& sample, DWORD gameMs, const BYTE* player) {
    constexpr DWORD cellSignature = 0x251C3, timerSignature = 0x28CAF;
    constexpr BYTE cellName[]{0xA4, 0x03, 'C', 'E', 'L', 'L', 0, 0xFB};
    constexpr BYTE timerCode[]{0xBD, 0x01, 0x02, 0x2C, 0x06, 0x84, 0x00, 0x02, 0x30, 0x06,
                               0x02, 0x2C, 0x06, 0x60, 0x00, 0x02, 0x30, 0x06, 0x02, 0x28, 0x06};
    constexpr BYTE cooldownCode[]{0x1C, 0x00, 0x02, 0x30, 0x06, 0x02, 0x78, 0x12};
    const auto missionOffset = ReadGlobal<DWORD>(jp::onMissionOffset);
    if (missionOffset && missionOffset <= jp::mainScriptSize - sizeof(LONG)) {
        sample.missionFlag = ReadGlobal<LONG>(jp::scriptSpace + missionOffset);
        sample.missionFlagValid = true;
    }
    jp::ScriptTelemetry cell{};
    auto address = ReadGlobal<DWORD>(jp::activeScriptHead);
    for (unsigned i = 0; address && i < jp::scriptPoolSize; ++i) {
        const auto offset = address - jp::scriptArray;
        if (offset >= jp::scriptPoolSize * jp::scriptStride || offset % jp::scriptStride)
            break;
        const auto* script = reinterpret_cast<const BYTE*>(address);
        address = ReadField<DWORD>(script, 0);
        if (!script[0x78])
            continue;
        const auto ip = ReadField<DWORD>(script, 0x10);
        if (ip > jp::scriptSpaceSize - sizeof(WORD))
            continue;
        // Retail stores SCRIPT_NAME lowercased in the running thread.
        const bool isCell = std::memcmp(script + 8, "cell", 5) == 0;
        if (!isCell && (!script[0x85] || sample.scriptCount == sample.scripts.size()))
            continue;
        auto& active = isCell ? cell : sample.scripts[sample.scriptCount++];
        std::memcpy(active.name.data(), script + 8, active.name.size() - 1);
        active.instruction = ip;
        active.opcode = ReadGlobal<WORD>(jp::scriptSpace + ip);
        const auto wake = ReadField<DWORD>(script, 0x7C);
        active.waitMs = wake > gameMs ? wake - gameMs : 0;
    }
    if (!sample.scriptCount && cell.name[0])
        sample.scripts[sample.scriptCount++] = cell;
    // The retail JP SCM layout is verified before interpreting CELL's globals.
    if (!cell.name[0] || missionOffset != 0x4E4 ||
        std::memcmp(reinterpret_cast<const void*>(jp::scriptSpace + cellSignature), cellName, sizeof cellName) ||
        std::memcmp(reinterpret_cast<const void*>(jp::scriptSpace + timerSignature), timerCode, sizeof timerCode) ||
        std::memcmp(reinterpret_cast<const void*>(jp::scriptSpace + 0x25291), cooldownCode, sizeof cooldownCode))
        return;
    const auto variable = [](DWORD offset) { return ReadGlobal<DWORD>(jp::scriptSpace + offset); };
    auto& phone = sample.phone;
    phone.startMs = variable(0x628);
    phone.delayMs = variable(0x1278);
    if (phone.delayMs != 20'000 && phone.delayMs != 60'000)
        return;
    if (variable(0x1270)) {
        phone.state = jp::PhoneState::Active;
    } else if (variable(0x384) != 1) {
        phone.state = jp::PhoneState::Locked;
    } else if (!variable(0x1268)) {
        phone.state = jp::PhoneState::WaitingToArm;
    } else {
        const auto remainingMs = jp::PhoneDelayRemaining(gameMs, phone.startMs, phone.delayMs);
        const auto scale = ReadGlobal<float>(jp::timeScale);
        // CTimer truncates the game milliseconds after each nominal 30 Hz update.
        const auto advanceMs = std::floor(1000.0 / 30 * scale);
        if (advanceMs >= 1 && std::isfinite(advanceMs))
            phone.remainingFrames = static_cast<DWORD>(std::ceil(remainingMs / advanceMs));
        const auto wanted = ReadWanted(ReadField<const BYTE*>(player, 0x5F4));
        phone.state = remainingMs ? jp::PhoneState::Delayed :
            (sample.missionFlag || player[0x3AC] || ReadField<float>(player, 0x354) <= 0 || wanted.level != 0) ?
                jp::PhoneState::Blocked : jp::PhoneState::Eligible;
    }
}

void ReadDialogue(jp::MemoryTelemetry& sample, DWORD cursor) {
    if (!ReadGlobal<BYTE>(missionAudioManager))
        return;
    for (unsigned i = 0; i < sample.dialogue.size(); ++i) {
        auto& voice = sample.dialogue[i];
        const auto id = ReadGlobal<DWORD>(missionAudioManager + missionAudioIdOffset + i * 4);
        const auto state = ReadGlobal<BYTE>(missionAudioManager + missionAudioStateOffset + i);
        if (state == 2)
            voice.state = jp::DialogueState::Finished;
        if (id >= 103 && id <= 1223) {
            if (const auto* label = MissionAudioLabel(id))
                std::snprintf(voice.name.data(), voice.name.size(), "%s", label);
            if (!voice.name[0])
                std::snprintf(voice.name.data(), voice.name.size(), "#%lu", id);
            voice.state = state == 1 ? jp::DialogueState::Playing : state == 2 ? jp::DialogueState::Finished :
                jp::DialogueState::Loading;
        }
        const auto& clock = missionAudioClocks[i];
        const bool clockMatches = (state == 2 && id == emptyMissionAudioId) ||
            (report->missionAudioClock.pauseStreams && state == 1) ||
            clock.finishAfter == report->missionAudioClock.FinishAfter(voice.name.data());
        if (clock.started && clock.finishAfter && cursor > clock.startedAt &&
            clockMatches) {
            // The boundary cursor is the update index used by the next script poll.
            voice.remainingFrames = clock.Sample(cursor).FramesUntilPoll();
            voice.timed = true;
            voice.state = voice.remainingFrames ? jp::DialogueState::Playing : jp::DialogueState::Finished;
            continue;
        }
        if (voice.state != jp::DialogueState::Playing)
            continue;
        static const auto streamPosition = GetDialogueStreamPosition();
        auto* stream = DialogueStream(i + 1);
        if (stream && streamPosition) {
            LONG total = 0, played = -1;
            streamPosition(stream, &total, &played);
            if (total > 0 && played >= 0 && played <= total) {
                voice.remainingFrames = jp::FramesForGameMilliseconds(static_cast<DWORD>(total - played));
                voice.timed = voice.estimate = true;
            }
        }
    }
}

jp::MemoryTelemetry ReadMemoryTelemetry(DWORD gameMs, DWORD cursor, const BYTE* player) {
    jp::MemoryTelemetry sample{};
    sample.available = player != nullptr;
    if (!sample.available)
        return sample;
    ReadScripts(sample, gameMs, player);
    ReadDialogue(sample, cursor);
    const auto* pool = ReadGlobal<const Pool*>(jp::vehiclePoolPointer);
    for (unsigned i = 0; i < sample.vehicles.size(); ++i) {
        auto& kept = sample.vehicles[i];
        kept.pointer = ReadGlobal<DWORD>(jp::keptVehicles + i * sizeof(DWORD));
        kept.registeredMs = ReadGlobal<DWORD>(jp::keptVehicleTimes + i * sizeof(DWORD));
        const auto* vehicle = reinterpret_cast<const BYTE*>(kept.pointer);
        if (!OccupiesPoolSlot(pool, vehicle, jp::vehicleStride))
            continue;
        kept.live = true;
        kept.ageMs = gameMs - kept.registeredMs;
        kept.model = ReadField<WORD>(vehicle, 0x5C);
        if (kept.model >= 130 && kept.model <= 236) {
            const auto* model = ReadGlobal<const BYTE*>(jp::modelInfoTable + kept.model * sizeof(DWORD));
            if (model)
                std::memcpy(kept.name.data(), model + 4, kept.name.size() - 1);
        }
    }
    return sample;
}

bool WeaponInputHeld();

void PublishLiveTelemetry(bool advancing, bool trackDialogueClock) {
    static jp::GameplayTelemetry previousPlayer{};
    static jp::ShotCadence cadence;
    if (!jp::Read(report->liveTelemetryEnabled))
        return;
    jp::LiveTelemetry sample{};
    sample.cursor = jp::Read(report->controlCursor);
    sample.timerFrame = ReadGlobal<LONG>(jp::frameCounter);
    sample.retailPlaying = ReadGlobal<BYTE>(jp::retailReplayMode) == jp::retailPlaybackMode;
    if (advancing && !sample.retailPlaying) {
        const auto gameMs = ReadGlobal<DWORD>(jp::gameClock);
        const auto mask = ReadGlobal<WORD>(jp::playerControlsDisabled);
        sample.player = ReadGameplayTelemetry(gameMs, mask, ReadGlobal<BYTE>(jp::cutsceneWorld) != 0);
        // Native running uses Miles playback position. The simulated deadline
        // applies to controlled authoring and deterministic review only.
        sample.memory = ReadMemoryTelemetry(gameMs, trackDialogueClock ? static_cast<DWORD>(sample.cursor) : 0,
                                            sample.player.valid ? GetPlayer() : nullptr);
    }
    const auto& weapon = sample.player.weapon;
    sample.ammoSpent = sample.player.valid ? jp::AmmoSpent(previousPlayer.weapon, weapon) : 0;
    cadence.Observe(static_cast<DWORD>(sample.cursor),
        sample.player.valid && jp::CanEstimateShot(previousPlayer, sample.player) && WeaponInputHeld(), sample.ammoSpent);
    previousPlayer = sample.player;
    sample.shotTiming = cadence.Timing();
    InterlockedIncrement(&report->liveTelemetryVersion);
    report->liveTelemetry = sample;
    InterlockedIncrement(&report->liveTelemetryVersion);
}

void PublishControlBoundary() {
    const bool restoring = InterlockedCompareExchange(&report->controlRestorePending,
        jp::RestoreApplying, jp::RestoreQueued) == jp::RestoreQueued;
    const bool force = jp::Read(report->controlForceSample) != 0;
    const auto frame = *reinterpret_cast<const LONG*>(jp::frameCounter);
    const auto time = *reinterpret_cast<const LONG*>(jp::gameClock);
    if (force)
        InterlockedExchange(&report->rngTraceActive, 0);
    if (restoring || force)
        ResetKeyboardQueue();
    jp::WorldDiagnostic rng{};
    ReadRng(rng);
    const bool retailPlaying = ReadGlobal<BYTE>(jp::retailReplayMode) == jp::retailPlaybackMode;
    const auto controlMask = retailPlaying ? WORD{} : ReadGlobal<WORD>(jp::playerControlsDisabled);
    const bool cutsceneOnly = !retailPlaying && ReadGlobal<BYTE>(jp::cutsceneWorld) != 0;
    const bool cdLastSectorValid = CdLastSectorLayoutMatches();
    const auto lastSector = cdLastSectorValid ? ReadGlobal<DWORD>(cdLastSector) : 0;
    auto& boundary = report->controlBoundary;
    if (!restoring && !force &&
        jp::Read(report->controlParked) && boundary.timerFrame == frame &&
        boundary.milliseconds == time && boundary.rngValid == rng.rngValid &&
        boundary.rngSeed == rng.rngSeed && boundary.cdLastSectorValid == cdLastSectorValid &&
        boundary.cdLastSector == lastSector && boundary.retailPlaying == retailPlaying &&
        boundary.player.controlMask == controlMask && boundary.player.cutsceneOnly == cutsceneOnly)
        return;
    InterlockedIncrement(&report->controlVersion);
    boundary.cursor = jp::Read(report->controlCursor);
    boundary.timerFrame = frame;
    boundary.milliseconds = time;
    boundary.worldCalls = jp::Read(report->worldCalls);
    boundary.clockSamples = jp::Read(report->clockSamples);
    boundary.clockRemainder = clockRemainder;
    boundary.rngSeed = rng.rngSeed;
    boundary.rngValid = rng.rngValid;
    boundary.cdLastSector = lastSector;
    boundary.cdLastSectorValid = cdLastSectorValid;
    boundary.retailPlaying = retailPlaying;
    TransferInput(boundary.input);
    boundary.lastStep = controlFrame;
    boundary.player = retailPlaying ? jp::GameplayTelemetry{} :
        ReadGameplayTelemetry(static_cast<DWORD>(time), controlMask, cutsceneOnly);
    boundary.lighting = retailPlaying ? jp::SceneLighting{} : ReadSceneLighting();
    boundary.dialogue = missionAudioClocks;
    boundary.gameplayDigestValid = boundary.player.valid;
    const auto* player = boundary.gameplayDigestValid ? GetPlayer() : nullptr;
    if (player) {
        const auto* vehicle = GetOccupiedVehicle(player);
        const auto* pool = *reinterpret_cast<const Pool* const*>(jp::vehiclePoolPointer);
        jp::GameplayState gameplay;
        ReadGameplay(gameplay, player, OccupiesPoolSlot(pool, vehicle, jp::vehicleStride) ? vehicle : nullptr);
        // A parked sample has no population-service call.
        gameplay.populationBranch = -1;
        boundary.gameplayDigest = jp::GameplayDigest(gameplay);
    }
    if (restoring) {
        const auto& restore = report->controlRestore;
        auto* diskPosition = cdLastSectorValid ? reinterpret_cast<volatile LONG*>(cdLastSector) : nullptr;
        bool accepted = ApplyCheckpoint(restore, boundary, restore.restoreRng ? RngRecord() : nullptr,
                                        diskPosition);
        if (accepted && report->rebaseCheckpointDirectory) {
            const LONG rebased = RebaseCheckpointDirectory();
            InterlockedExchange(&report->checkpointDirectoryResult, rebased);
            accepted = rebased > 0;
        }
        if (accepted) {
            InterlockedExchange(&report->controlCursor, boundary.cursor);
            clockRemainder = boundary.clockRemainder;
            missionAudioClocks = restore.dialogue;
            if (report->missionAudioClock.pauseStreams)
                ParkRestoredDialogueStreams();
            boundary.dialogue = missionAudioClocks;
        }
        InterlockedExchange(&report->controlRestoreAccepted, accepted);
    }
    boundary.memory = ReadMemoryTelemetry(static_cast<DWORD>(time), static_cast<DWORD>(boundary.cursor), player);
    InterlockedIncrement(&report->controlVersion);
    InterlockedExchange(&report->controlParked, 1);
    if (force)
        InterlockedExchange(&report->controlForceSample, 0);
    if (restoring)
        InterlockedExchange(&report->controlRestorePending, jp::RestoreIdle);
}

void ReadMatrix(const BYTE* entity, float (&matrix)[12]) {
    for (unsigned vector = 0; vector < 4; ++vector)
        std::memcpy(matrix + vector * 3, entity + 4 + vector * 0x10, 3 * sizeof(float));
}

jp::AutomobileState ReadAutomobile(const BYTE* vehicle) {
    constexpr BYTE steering[]{0xD9, 0x9D, 0x98, 0x02, 0x00, 0x00};
    constexpr BYTE padHistory[]{0x66, 0x89, 0x51, 0x54, 0x8B, 0x41, 0x68};
    constexpr BYTE wheelContact[]{0xC7, 0x84, 0x95, 0xA4, 0x04, 0x00, 0x00};
    static const bool matches =
        std::memcmp(reinterpret_cast<const void*>(0x588E23), steering, sizeof steering) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(0x4AA950), padHistory, sizeof padHistory) == 0 &&
        std::memcmp(reinterpret_cast<const void*>(0x595A3A), wheelContact, sizeof wheelContact) == 0;
    if (!matches || ReadField<DWORD>(vehicle, 0x29C) != 0)
        return {};

    jp::AutomobileState state{};
    state.controls = {ReadField<float>(vehicle, 0x298), ReadField<float>(vehicle, 0x1EC),
                      ReadField<float>(vehicle, 0x1F0), ReadField<float>(vehicle, 0x1F4)};
    state.suspension = ReadField<decltype(state.suspension)>(vehicle, 0x484);
    state.wheelContact = ReadField<decltype(state.wheelContact)>(vehicle, 0x4A4);
    constexpr DWORD pad = jp::controllerNew;
    state.steeringHistory = ReadGlobal<decltype(state.steeringHistory)>(pad + 0x54);
    state.steeringHistoryIndex = ReadGlobal<DWORD>(pad + 0x68);
    state.padMode = ReadGlobal<WORD>(pad + 0xEC);
    state.controlMask = ReadGlobal<WORD>(jp::playerControlsDisabled);
    state.valid = true;
    return state;
}

void ReadGameplay(jp::GameplayState& state, const BYTE* player, const BYTE* vehicle) {
    state = {};
    state.timerFrame = *reinterpret_cast<const DWORD*>(jp::frameCounter);
    state.gameMs = *reinterpret_cast<const DWORD*>(jp::gameClock);
    ReadMatrix(player, state.matrix);
    state.populationBranch = populationBranch;
    state.lighting = ReadSceneLighting();
    if (vehicle) {
        state.vehicleModel = ReadField<WORD>(vehicle, 0x5C);
        ReadMatrix(vehicle, state.vehicleMatrix);
        std::memcpy(state.vehicleVelocity, vehicle + 0x70, sizeof state.vehicleVelocity);
        state.vehicleHealth = ReadField<float>(vehicle, 0x204);
        state.automobile = ReadAutomobile(vehicle);
    }
}

void TraceGameplay(jp::GameplayPhase phase) {
    if (!activeGameplayTrace || ReadGlobal<BYTE>(jp::retailReplayMode) == jp::retailPlaybackMode)
        return;
    if (const auto player = GetPlayer()) {
        jp::GameplayState sample;
        ReadGameplay(sample, player, GetOccupiedVehicle(player));
        activeGameplayTrace->Store(phase, sample);
    }
}

jp::AutomobilePhysicsState ReadAutomobilePhysics(const BYTE* car) {
    jp::AutomobilePhysicsState state{};
    for (unsigned i = 0; i < 4; ++i)
        std::memcpy(state.matrix.data() + i * 3, car + 4 + i * 0x10, 3 * sizeof(DWORD));
    state.velocity = ReadField<decltype(state.velocity)>(car, 0x70);
    state.suspension = ReadField<decltype(state.suspension)>(car, 0x484);
    state.previousSuspension = ReadField<decltype(state.previousSuspension)>(car, 0x494);
    state.contact = ReadField<decltype(state.contact)>(car, 0x4A4);
    state.timeStep = ReadGlobal<DWORD>(jp::timeStep);
    state.entityFlags = ReadField<decltype(state.entityFlags)>(car, 0x50);
    state.engineGearChange = (ReadField<BYTE>(car, 0x1FC) & 0x80) != 0;
    return state;
}

constexpr DWORD automobileVtable = 0x6980C8;
constexpr DWORD automobilePhysicsTargets[]{0x592DF0, 0x4B8DD0, 0x4B8A40};

template<jp::AutomobilePhysicsPhase phase>
void __fastcall TraceAutomobilePhysics(BYTE* car, void*) {
    jp::AutomobilePhysicsEvent* event = nullptr;
    if (activeAutomobilePhysics && car == tracedAutomobile) {
        auto& trace = *activeAutomobilePhysics;
        if (trace.count < std::size(trace.calls)) {
            event = &trace.calls[trace.count++];
            event->phase = phase;
            event->returnAddress = reinterpret_cast<DWORD>(_ReturnAddress());
            event->before = ReadAutomobilePhysics(car);
        } else {
            ++trace.dropped;
        }
    }
    using OriginalCall = void (__thiscall*)(BYTE*);
    reinterpret_cast<OriginalCall>(automobilePhysicsTargets[static_cast<unsigned>(phase)])(car);
    if (event)
        event->after = ReadAutomobilePhysics(car);
}

bool BeginAutomobilePhysicsTrace(DWORD& protection) {
    if (!activeGameplayTrace || !report->traceAutomobilePhysics ||
        ReadGlobal<BYTE>(jp::retailReplayMode) == jp::retailPlaybackMode)
        return false;
    const auto player = GetPlayer();
    const auto car = player ? GetOccupiedVehicle(player) : nullptr;
    if (!car || ReadField<DWORD>(car, 0) != automobileVtable)
        return false;

    auto* slots = reinterpret_cast<DWORD*>(automobileVtable + 0x20);
    constexpr auto size = sizeof automobilePhysicsTargets;
    // The JP constructor uses this vtable. Its three world calls have no stack arguments.
    if (std::memcmp(slots, automobilePhysicsTargets, size) != 0)
        return false;
    if (!VirtualProtect(slots, size, PAGE_READWRITE, &protection))
        return false;
    const DWORD hooks[]{reinterpret_cast<DWORD>(TraceAutomobilePhysics<jp::AutomobilePhysicsPhase::Control>),
                        reinterpret_cast<DWORD>(TraceAutomobilePhysics<jp::AutomobilePhysicsPhase::Collision>),
                        reinterpret_cast<DWORD>(TraceAutomobilePhysics<jp::AutomobilePhysicsPhase::Shift>)};
    tracedAutomobile = car;
    activeAutomobilePhysics = &activeGameplayTrace->physics;
    activeAutomobilePhysics->captured = true;
    std::memcpy(slots, hooks, size);
    return true;
}

void EndAutomobilePhysicsTrace(DWORD protection) {
    activeAutomobilePhysics = nullptr;
    tracedAutomobile = nullptr;
    auto* slots = reinterpret_cast<DWORD*>(automobileVtable + 0x20);
    constexpr auto size = sizeof automobilePhysicsTargets;
    std::memcpy(slots, automobilePhysicsTargets, size);
    DWORD ignored;
    VirtualProtect(slots, size, protection, &ignored);
}

bool ReadPlayer(jp::PlayerState& state) {
    const auto player = GetPlayer();
    if (!player)
        return false;
    const auto vehicle = GetOccupiedVehicle(player);
    ReadGameplay(state, player, vehicle);
    state.beforeWorld = {};
    state.afterIdle = ReadWorldDiagnostic(player, vehicle);
    return true;
}

bool ReadPlaybackPlayer(jp::PlayerState& state) {
    if ((!report->retailTest.active && !report->movieRetailEnabled) ||
        ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode) {
        if (ReadPlayer(state))
            return true;
        if (!report->startup.opening.enabled)
            return false;
    }
    // Retail replay or the first opening frames can lack an ordinary player sample.
    state = {};
    state.timerFrame = ReadGlobal<DWORD>(jp::frameCounter);
    state.gameMs = ReadGlobal<DWORD>(jp::gameClock);
    state.populationBranch = populationBranch;
    ReadRng(state.afterIdle);
    return true;
}

LONG CheckRestore(LONG command) {
    if (command != jp::PlaybackArmed)
        return command;
    const auto frame = *reinterpret_cast<const DWORD*>(jp::frameCounter);
    const auto previous = lastArmedFrame;
    lastArmedFrame = frame;
    if (!jp::Read(report->armed)) {
        InterlockedExchange(&report->armed, 1);
        return command;
    }
    if (frame >= previous) {
        jp::WorldDiagnostic rng{};
        ReadRng(rng);
        InterlockedExchange(&report->beforeRestoreSeed, static_cast<LONG>(rng.rngSeed));
        InterlockedExchange(&report->beforeRestoreSeedValid, static_cast<LONG>(rng.rngValid));
        return command;
    }
    if (*reinterpret_cast<const DWORD*>(jp::gameClock) !=
        static_cast<DWORD>(jp::Read(report->restoreGameMs))) {
        InterlockedExchange(&report->command, jp::Run);
        InterlockedExchange(&report->playbackError, 4);
        return jp::Run;
    }
    InterlockedExchange(&report->commandDeadline, static_cast<LONG>(
        GetTickCount() + jp::PlaybackBudget(static_cast<DWORD>(jp::Read(report->playbackCount)))));
    if (InterlockedCompareExchange(&report->command, jp::Playback, jp::PlaybackArmed) != jp::PlaybackArmed)
        return jp::Run;
    InterlockedExchange(&report->restored, 1);
    return jp::Playback;
}

void CaptureInput(bool frontend) {
    auto state = jp::Read(report->captureState);
    if (state == jp::CaptureStop) {
        InterlockedCompareExchange(&report->captureState, jp::CaptureIdle, jp::CaptureStop);
        return;
    }
    if (state == jp::CaptureRequest) {
        InterlockedExchange(&report->inputCount, 0);
        state = InterlockedCompareExchange(&report->captureState, jp::CaptureActive,
                                           jp::CaptureRequest);
        if (state != jp::CaptureRequest)
            return;
        state = jp::CaptureActive;
    }
    if (state != jp::CaptureActive)
        return;
    const auto index = static_cast<unsigned>(jp::Read(report->inputCount));
    if (index >= jp::captureLimit)
        return;
    auto& frame = report->inputs[index];
    frame.timerFrame = *reinterpret_cast<const DWORD*>(jp::frameCounter);
    frame.frontend = frontend;
    frame.userPause = *reinterpret_cast<const BYTE*>(jp::userPause);
    frame.codePause = *reinterpret_cast<const BYTE*>(jp::codePause);
    auto& input = frame.input;
    TransferInput(input);
    // The standalone menu loop can run thousands of times per second.
    if (frontend && index) {
        const auto& last = report->inputs[index - 1];
        if (last.frontend && last.userPause == frame.userPause &&
            last.codePause == frame.codePause && last.input == input)
            return;
    }
    InterlockedIncrement(&report->inputCount);
}

BOOL WINAPI TimerCounter(LARGE_INTEGER* value) {
    using Counter = BOOL (WINAPI*)(LARGE_INTEGER*);
    const auto original = *reinterpret_cast<Counter*>(jp::counterImport);
    const auto success = original(value);
    bool virtualApplied = false;
    bool tracedApplied = false;
    if (success && sampleVirtualClock) {
        const auto divisor = *reinterpret_cast<const DWORD*>(jp::timerTicksPerMs);
        if (divisor && divisor <= 1'000'000) {
            const auto numerator = static_cast<std::uint64_t>(divisor) * 1000 + clockRemainder;
            const auto ticks = static_cast<LONG>(numerator / 30);
            clockRemainder = static_cast<DWORD>(numerator % 30);
            // The retail timer subtracts this baseline immediately after this call.
            // Keeping the returned counter real also keeps the next wall frame anchored.
            auto baseline = value->QuadPart - ticks;
            std::memcpy(reinterpret_cast<void*>(jp::previousCounter), &baseline, sizeof baseline);
            InterlockedExchange(&report->clockTicks, ticks);
            InterlockedExchange(&report->ticksPerMs, static_cast<LONG>(divisor));
            InterlockedIncrement(&report->clockSamples);
            if (playbackFrame)
                ++playbackClockSamples;
            virtualApplied = true;
        }
    }
    if (success && observedRetailTimer) {
        auto& timer = *observedRetailTimer;
        const auto divisor = ReadGlobal<DWORD>(jp::timerTicksPerMs);
        if (replayClock && !timer.clockTraceMismatch) {
            const auto* expected = replayClock->Match(timer.updates, replayClockSite, divisor);
            const auto ticks = static_cast<DWORD>(value->LowPart) - ReadGlobal<DWORD>(jp::previousCounter);
            if (!expected || (timer.updates == 0 && (!virtualApplied || ticks != expected->ticks)) ||
                (timer.updates != 0 && sampleVirtualClock)) {
                timer.clockTraceMismatch = timer.updates + 1;
            } else if (timer.updates != 0) {
                // Replace only the elapsed input. Retail computes scaling, truncation and clamping.
                const auto baseline = value->QuadPart - expected->ticks;
                std::memcpy(reinterpret_cast<void*>(jp::previousCounter), &baseline, sizeof baseline);
                tracedApplied = true;
            }
        }
        const auto before = ReadGlobal<DWORD>(jp::frameCounter);
        if (timer.capture && timer.updates < jp::retailTimerCapacity) {
            auto& sample = timer.samples[timer.updates];
            sample.frameBefore = before;
            sample.msBefore = ReadGlobal<DWORD>(jp::gameClock);
            // Match the low-DWORD subtraction and 31-bit mask in JP at 0x4D08C3.
            sample.elapsedTicks = (static_cast<DWORD>(value->LowPart) -
                                   ReadGlobal<DWORD>(jp::previousCounter)) & 0x7fff'ffff;
            sample.ticksPerMs = divisor;
            sample.timeScaleBits = ReadGlobal<DWORD>(jp::timeScale);
            sample.virtualClock = virtualApplied;
            sample.tracedClock = tracedApplied;
        }
        timer.Observe(before);
    }
    return success;
}

bool InstallClockHook() {
    if (clockHookInstalled)
        return true;
    auto code = reinterpret_cast<BYTE*>(jp::timerCounterCall);
    constexpr BYTE increment[]{0xFF, 0x05, 0xA8, 0xA8, 0xA0, 0x00};
    if (code[0] != 0xFF || code[1] != 0x15 || ReadField<DWORD>(code, 2) != jp::counterImport ||
        std::memcmp(reinterpret_cast<const void*>(0x4D0C35), increment, sizeof increment) != 0)
        return false;
    DWORD protection;
    constexpr SIZE_T size = 6;
    if (!VirtualProtect(code, size, PAGE_EXECUTE_READWRITE, &protection))
        return false;
    const DWORD displacement = reinterpret_cast<DWORD>(TimerCounter) - jp::timerCounterCall - 5;
    code[0] = 0xE8;
    std::memcpy(code + 1, &displacement, sizeof displacement);
    code[5] = 0x90;
    FlushInstructionCache(GetCurrentProcess(), code, size);
    DWORD ignored;
    VirtualProtect(code, size, protection, &ignored);
    clockHookInstalled = true;
    return true;
}

using VoidCall = void (__cdecl*)();
using IdleCall = void (__cdecl*)(void*);
using StreamingCall = void (__cdecl*)(const void*);

constexpr DWORD streamingDisabled = 0xA0DB2E, streamingCutscene = 0xA0DB74,
                streamingRequests = 0x97235C, streamingPriority = 0xA0DB51,
                streamingArea = 0x975818, pedStreamingCountdown = 0x6F475C,
                streamingChannelError = 0x94AB68, streamingChannelStride = 0x38,
                streamingChannelState = 0x80E6D0, streamingChannelModels = 0x80E6B0;
constexpr DWORD streamingRequestHead = 0x975724, streamingRequestEnd = 0xA0A204,
                streamingPriorityRequests = 0x97C894;
using jp::streamingInfoBase;
using jp::streamingInfoStride;
using jp::streamingInfoCount;

jp::PedStreamState ReadPedStreamState(bool sampleModels = true) {
    constexpr DWORD groupAddress = 0x97C200, groupModels = 0x7D1128, selected = 0x85E008,
                    modelInfo = 0x92A4D0, modelLoadState = 0x94ADE0;
    constexpr LONG groupCount = 67, modelCount = 6500;
    jp::PedStreamState state{};
    state.countdown = ReadGlobal<LONG>(pedStreamingCountdown);
    state.initialized = ReadGlobal<BYTE>(0x6F4760) != 0;
    state.group = ReadGlobal<LONG>(groupAddress);
    state.selectedCount = ReadGlobal<LONG>(0x97C348);
    state.requests = ReadGlobal<LONG>(streamingRequests);
    state.channelError = ReadGlobal<LONG>(streamingChannelError);
    state.channelState[0] = ReadGlobal<LONG>(streamingChannelState);
    state.channelState[1] = ReadGlobal<LONG>(streamingChannelState + streamingChannelStride);
    state.groupValid = state.group >= 0 && state.group < groupCount;
    state.sampledModels = sampleModels;
    if (!sampleModels)
        return state;
    for (unsigned i = 0; i < jp::pedStreamSlots; ++i) {
        auto& slot = state.slots[i];
        slot.selected = ReadGlobal<BYTE>(selected + i) != 0;
        slot.model = slot.references = slot.loadState = -1;
        if (!slot.selected || !state.groupValid)
            continue;
        const auto index = static_cast<DWORD>(state.group) * jp::pedStreamSlots + i;
        slot.model = ReadGlobal<LONG>(groupModels + index * 4);
        if (slot.model >= 0 && slot.model < modelCount) {
            const auto model = static_cast<DWORD>(slot.model);
            const auto* info = ReadGlobal<const BYTE*>(modelInfo + model * 4);
            if (info)
                slot.references = ReadField<WORD>(info, 0x24);
            slot.loadState = ReadGlobal<BYTE>(modelLoadState + model * 20);
        }
    }
    return state;
}

void __cdecl StreamingGate(const void* position) {
    reinterpret_cast<StreamingCall>(jp::pedStreamingGate.target)(position);
    if (!streamingFrame || report->pedStream.mode == jp::PedStreamMode::Boundaries)
        return;
    auto& frame = *streamingFrame;
    ++frame.gateCalls;
    frame.gateRequests = ReadGlobal<LONG>(streamingRequests);
    frame.gateArea = ReadGlobal<LONG>(streamingArea);
    frame.gateDisabled = ReadGlobal<BYTE>(streamingDisabled);
    frame.gateCutscene = ReadGlobal<BYTE>(streamingCutscene);
    frame.gatePriority = ReadGlobal<BYTE>(streamingPriority);
    frame.gateReplay = ReadGlobal<BYTE>(jp::retailReplayMode);
    if (report->pedStream.mode == jp::PedStreamMode::Gate) {
        frame.gateCountdown = ReadGlobal<LONG>(pedStreamingCountdown);
        frame.before.channelState[0] = ReadGlobal<LONG>(streamingChannelState);
        frame.before.channelState[1] = ReadGlobal<LONG>(streamingChannelState + streamingChannelStride);
    }
}

void __cdecl StreamingZone(const void* position) {
    auto* frame = report->pedStream.mode == jp::PedStreamMode::Calls ? streamingFrame : nullptr;
    if (frame) {
        if (++frame->zoneCalls == 1)
            frame->before = ReadPedStreamState();
        if (reinterpret_cast<DWORD>(_ReturnAddress()) == jp::pedStreamingScene.address + 5)
            ++frame->sceneCalls;
    }
    reinterpret_cast<StreamingCall>(jp::pedStreamingUpdate.target)(position);
    if (frame)
        frame->after = ReadPedStreamState();
}

bool InstallTraceCall(jp::CallSite site, DWORD callback) {
    auto* code = reinterpret_cast<BYTE*>(site.address);
    if (code[0] != 0xE8 || site.address + 5 + ReadField<DWORD>(code, 1) != site.target)
        return false;
    DWORD protection;
    if (!VirtualProtect(code, 5, PAGE_EXECUTE_READWRITE, &protection))
        return false;
    const DWORD displacement = callback - site.address - 5;
    std::memcpy(code + 1, &displacement, sizeof displacement);
    FlushInstructionCache(GetCurrentProcess(), code, 5);
    DWORD ignored;
    VirtualProtect(code, 5, protection, &ignored);
    return true;
}

constexpr jp::CallSite pedFootDustSpawn{0x50444E, 0x563BA0};

void* __cdecl TracePedFootDust(DWORD type, const void* position, const void* direction,
                              void* entity, float size, const void* colour, int rotationStep,
                              int rotation, int firstFrame, int lifespan) {
    using AddParticle = decltype(&TracePedFootDust);
    const auto add = reinterpret_cast<AddParticle>(pedFootDustSpawn.target);
    const auto mode = jp::Read(report->rngTraceActive);
    if (type != 0x35 || (mode != jp::RngTracePlayback && (mode != jp::RngTraceStep || !report->controlTraceRng)))
        return add(type, position, direction, entity, size, colour, rotationStep, rotation, firstFrame, lifespan);
    auto& trace = report->playbackRng;
    const auto index = trace.dustCount++;
    if (index >= std::size(trace.dust))
        return add(type, position, direction, entity, size, colour, rotationStep, rotation, firstFrame, lifespan);
    auto& sample = trace.dust[index];
    // These are the same inputs the JP particle allocator reads for its early-out checks.
    sample = {ReadField<std::array<float, 3>>(static_cast<const BYTE*>(position), 0),
              ReadGlobal<std::array<float, 3>>(0x7E16C0),
              ReadGlobal<float>(0x972430 + type * 0x94 + 0x18), ReadGlobal<DWORD>(0x97D03C) != 0, false};
    auto* result = add(type, position, direction, entity, size, colour, rotationStep, rotation, firstFrame, lifespan);
    sample.spawned = result != nullptr;
    return result;
}

bool InstallPedFootDustTrace() {
    static const bool installed = InstallTraceCall(pedFootDustSpawn, reinterpret_cast<DWORD>(TracePedFootDust));
    return installed;
}

constexpr jp::CallSite processScript{0x4505B5, 0x4500E0};
constexpr jp::CallSite executeScriptCommand{0x450125, 0x44FF50};
constexpr jp::CallSite compareModelLoaded{0x458DC7, 0x464270};

jp::MissionScriptState ReadMissionScript(const BYTE* script) {
    std::uint64_t locals = 14695981039346656037ULL;
    // Sixteen script variables followed by two script timers.
    for (unsigned i = 0x30; i < 0x78; ++i) {
        locals ^= script[i];
        locals *= 1099511628211ULL;
    }
    return {ReadField<DWORD>(script, 0x10), ReadField<DWORD>(script, 0x7C), locals,
            ReadField<WORD>(script, 0x2C), script[0x78] != 0, script[0x79] != 0};
}

void RecordScriptCommand(const BYTE* script);

BYTE __fastcall TraceScriptCommand(const BYTE* script, void*) {
    auto* tick = activeMissionScript;
    if (tick && script == tracedMissionScript) {
        const DWORD instruction = ReadField<DWORD>(script, 0x10);
        if (tick->commands < tick->instructionPrefix.size())
            tick->instructionPrefix[tick->commands] = instruction;
        if (!tick->commands++)
            tick->firstInstruction = instruction;
        tick->lastInstruction = instruction;
        for (unsigned shift = 0; shift < 32; shift += 8) {
            tick->flow ^= (instruction >> shift) & 0xff;
            tick->flow *= 1099511628211ULL;
        }
    }
    RecordScriptCommand(script);
    return reinterpret_cast<BYTE (__thiscall*)(const BYTE*)>(executeScriptCommand.target)(script);
}

// Record every command the VM is about to execute when the controller asks for
// it, grouped per running script pointer.
void RecordScriptCommand(const BYTE* script) {
    if (!report)
        return;
    InterlockedIncrement(&report->scriptCommandCalls);
    if (!jp::Read(report->traceScriptCommands))
        return;
    const auto used = static_cast<unsigned>(jp::Read(report->scriptCommandListsUsed));
    jp::ScriptCommandList* list = nullptr;
    for (unsigned i = 0; i < used && i < jp::scriptCommandLists; ++i)
        if (report->scriptCommandList[i].script == reinterpret_cast<DWORD>(script)) {
            list = &report->scriptCommandList[i];
            break;
        }
    if (!list) {
        if (used >= jp::scriptCommandLists)
            return;
        list = &report->scriptCommandList[used];
        list->script = reinterpret_cast<DWORD>(script);
        list->count = 0;
        list->dropped = 0;
        std::memcpy(list->name, script + 8, sizeof list->name - 1);
        list->name[sizeof list->name - 1] = 0;
        InterlockedExchange(&report->scriptCommandListsUsed, static_cast<LONG>(used + 1));
    }
    if (list->count >= jp::scriptCommandInstructions) {
        ++list->dropped;
        return;
    }
    const auto ip = ReadField<DWORD>(script, 0x10);
    const auto slot = list->count++;
    list->instruction[slot] = ip;
    list->opcode[slot] = ip + sizeof(WORD) <= jp::scriptSpaceSize ? ReadGlobal<WORD>(jp::scriptSpace + ip) : 0;
}

void __fastcall TraceModelLoaded(const BYTE* script, DWORD modelTimesFive, BYTE loaded) {
    if (auto* tick = activeMissionScript; tick && script == tracedMissionScript) {
        const auto index = tick->modelCheckCount++;
        if (index < tick->modelChecks.size())
            tick->modelChecks[index] = {static_cast<WORD>(modelTimesFive / 5), loaded != 0};
    }
    reinterpret_cast<void (__thiscall*)(const BYTE*, BYTE)>(compareModelLoaded.target)(script, loaded);
}

BYTE __fastcall TraceMissionScript(const BYTE* script, void*) {
    jp::MissionScriptTick* tick = nullptr;
    if (activeGameplayTrace && activeGameplayTrace->scripts.captured && script[0x85]) {
        auto& trace = activeGameplayTrace->scripts;
        if (trace.count < std::size(trace.ticks)) {
            tick = &trace.ticks[trace.count++];
            *tick = {};
            std::memcpy(tick->name.data(), script + 8, tick->name.size() - 1);
            tick->before = ReadMissionScript(script);
            tick->flow = 14695981039346656037ULL;
        } else {
            ++trace.dropped;
        }
    }
    const auto previous = activeMissionScript;
    const auto previousScript = tracedMissionScript;
    activeMissionScript = tick;
    tracedMissionScript = tick ? script : nullptr;
    const auto result = reinterpret_cast<BYTE (__thiscall*)(const BYTE*)>(processScript.target)(script);
    activeMissionScript = previous;
    tracedMissionScript = previousScript;
    if (tick)
        tick->after = ReadMissionScript(script);
    return result;
}

unsigned InstallMissionScriptHooks() {
    static const auto mask = [] {
        unsigned result = 0;
        if (InstallTraceCall(processScript, reinterpret_cast<DWORD>(TraceMissionScript)))
            result |= 1;
        if (InstallTraceCall(executeScriptCommand, reinterpret_cast<DWORD>(TraceScriptCommand)))
            result |= 2;
        // The opcode handler leaves the resolved model times five in EDX and pushes the retail result.
        constexpr BYTE modelOperand[]{0x8D, 0x14, 0x92, 0x80, 0x3C, 0x95, 0xE0, 0xAD, 0x94,
                                      0, 1, 0x75, 2, 0xB0, 1, 0x89, 0xE9, 0x50};
        if (result == 3 &&
            std::memcmp(reinterpret_cast<const void*>(0x458DB5), modelOperand, sizeof modelOperand) == 0 &&
            InstallTraceCall(compareModelLoaded, reinterpret_cast<DWORD>(TraceModelLoaded)))
            result |= 4;
        return result;
    }();
    return mask;
}

void __fastcall RenderPreviewBlur(void* camera, void*) {
    if (playbackFrame && report->previewWithoutBlur) {
        InterlockedIncrement(&report->previewBlurSkipped);
        return;
    }
    reinterpret_cast<void (__thiscall*)(void*)>(jp::renderMotionBlur.target)(camera);
}

bool InstallPreviewBlurHook() {
    static const bool installed = InstallTraceCall(jp::renderMotionBlur, reinterpret_cast<DWORD>(RenderPreviewBlur));
    return installed;
}

constexpr jp::CallSite renderFadeStatus{0x4A5752, 0x46FAA7};
constexpr jp::CallSite renderFadeList{0x4A5765, 0x4C9B80};
constexpr jp::CallSite prepareFadeEntities{0x4A576A, 0x4C9B10};
constexpr jp::CallSite renderFadeRectangle{0x4A6B53, 0x5779E0};
constexpr jp::CallSite renderFadeWorldEnd{0x4A59AE, 0x4A5AB0};
constexpr jp::CallSite rngStoreLookup{0x648A3A, jp::rngTlsLookup};
constexpr jp::CallSite rngResultLookup{0x648A45, jp::rngTlsLookup};
bool previewFadeThisFrame;
bool previewFadeUpdate;

const BYTE* __cdecl FadeRenderRngLookup(int create) {
    if (fadeRenderRngActive)
        return reinterpret_cast<const BYTE*>(fadeRenderRngRecord.data());
    return reinterpret_cast<RngLookup>(jp::rngTlsLookup)(create);
}

void __cdecl EndFadePreviewWorld() {
    reinterpret_cast<void (__cdecl*)()>(renderFadeWorldEnd.target)();
    fadeRenderRngActive = false;
}

void __cdecl BuildFadePreviewList() {
    const auto build = reinterpret_cast<void (__cdecl*)()>(renderFadeList.target);
    if (!fadeRenderRngActive) {
        build();
        return;
    }
    // On a black frame retail skips this scan, including its model requests and
    // priority writes. Use the renderer's existing no-streaming path for the preview.
    const auto disabled = reinterpret_cast<volatile BYTE*>(streamingDisabled);
    const auto priority = reinterpret_cast<volatile BYTE*>(streamingPriority);
    const auto wasDisabled = *disabled;
    const auto previousPriority = *priority;
    const auto requests = ReadGlobal<LONG>(streamingRequests);
    *disabled = 1;
    build();
    *priority = previousPriority;
    *disabled = wasDisabled;
    InterlockedIncrement(&report->previewFadeListBuilds);
    if (ReadGlobal<LONG>(streamingRequests) != requests)
        InterlockedIncrement(&report->previewFadeQueueChanges);
}

void __cdecl PrepareFadePreviewEntities() {
    if (fadeRenderRngActive) {
        // Retail leaves pedestrian animation matrices alone on fully black frames.
        // The simulation can read those matrices on a later update.
        InterlockedIncrement(&report->previewFadePreRenderSkipped);
        return;
    }
    reinterpret_cast<void (__cdecl*)()>(prepareFadeEntities.target)();
}

int __fastcall PreviewFadeStatus(void* camera, void*) {
    const int status = reinterpret_cast<int (__thiscall*)(void*)>(renderFadeStatus.target)(camera);
    if (!previewFadeUpdate || jp::Read(report->previewFadeHooks) != 1)
        return status;
    const auto* cam = static_cast<const BYTE*>(camera);
    auto& sample = report->previewFadeSample;
    sample.sampled = true;
    sample.frame = ReadGlobal<DWORD>(jp::frameCounter);
    sample.status = static_cast<DWORD>(status);
    sample.alpha = ReadGlobal<BYTE>(0xA0DB26);
    sample.direction = ReadField<WORD>(cam, 0x940);
    sample.fading = ReadField<BYTE>(cam, 0x86B) != 0;
    sample.splash = ReadField<BYTE>(cam, 0x74) != 0;
    sample.cutscene = ReadGlobal<BYTE>(jp::cutsceneRunning) || ReadGlobal<BYTE>(jp::cutsceneWorld) ||
        ReadGlobal<DWORD>(jp::cutsceneLoadStage);
    sample.controlMask = ReadGlobal<WORD>(jp::playerControlsDisabled);
    sample.black = !ReadGlobal<BYTE>(0xA0DB5B) && !ReadGlobal<BYTE>(0xA0DB31) && !ReadGlobal<BYTE>(0xA0DAFD);
    // A mission can restore control while the camera is still holding a completed fade-out.
    const bool returning = sample.fading ? sample.direction == 1 : status == 2;
    if (!status || !returning || sample.splash || sample.cutscene || sample.controlMask || !sample.black)
        return status;
    sample.movementReady = ReadGameplayTelemetry(ReadGlobal<DWORD>(jp::gameClock), 0, false).movement ==
                           jp::MovementControl::Ready;
    previewFadeThisFrame = sample.movementReady;
    if (previewFadeThisFrame && status == 2) {
        const auto* record = RngRecord();
        if (!record) {
            previewFadeThisFrame = false;
            return status;
        }
        static_assert(jp::rngSeedOffset == 2 * sizeof(DWORD));
        // Only the extra draw path sees this record. The retail RNG still runs
        // its own algorithm, and its actual TLS seed is never changed here.
        fadeRenderRngRecord[2] = ReadField<DWORD>(record, jp::rngSeedOffset);
        fadeRenderRngActive = true;
        sample.showedWorld = true;
        InterlockedIncrement(&report->previewFadeWorldFrames);
        return 1;
    }
    return status;
}

void __cdecl PreviewFadeRectangle(const void* rectangle, const std::array<BYTE, 4>* colour) {
    const auto draw = reinterpret_cast<void (__cdecl*)(const void*, const std::array<BYTE, 4>*)>(
        renderFadeRectangle.target);
    if (!previewFadeThisFrame || !ReadGlobal<BYTE>(0xA0DB26) || ReadGlobal<BYTE>(0x7E1704)) {
        draw(rectangle, colour);
        return;
    }
    // The retail rectangle combines the camera fade with the player's brightness setting.
    const int brightness = ReadGlobal<int>(jp::menuManager + 0x18);
    const int clamped = brightness < 50 ? 50 : brightness > 256 ? 256 : brightness;
    const std::array<BYTE, 4> brightnessOnly{0, 0, 0, static_cast<BYTE>(clamped < 255 ? 255 - clamped : 0)};
    draw(rectangle, &brightnessOnly);
    report->previewFadeSample.hidOverlay = true;
    InterlockedIncrement(&report->previewFadeDraws);
}

void InstallPreviewFadeHooks() {
    if (!jp::Read(report->previewFadeHooks)) {
        const bool installed =
            jp::Read(report->rngTraceInstalled) &&
            InstallTraceCall(rngStoreLookup, reinterpret_cast<DWORD>(FadeRenderRngLookup)) &&
            InstallTraceCall(rngResultLookup, reinterpret_cast<DWORD>(FadeRenderRngLookup)) &&
            InstallTraceCall(renderFadeList, reinterpret_cast<DWORD>(BuildFadePreviewList)) &&
            InstallTraceCall(prepareFadeEntities, reinterpret_cast<DWORD>(PrepareFadePreviewEntities)) &&
            InstallTraceCall(renderFadeWorldEnd, reinterpret_cast<DWORD>(EndFadePreviewWorld)) &&
            InstallTraceCall(renderFadeStatus, reinterpret_cast<DWORD>(PreviewFadeStatus)) &&
            InstallTraceCall(renderFadeRectangle, reinterpret_cast<DWORD>(PreviewFadeRectangle));
        InterlockedExchange(&report->previewFadeHooks, installed ? 1 : -1);
    }
}

const BYTE* __cdecl ObserveCutsceneGate(int pad) {
    if (jp::Read(report->controlActive))
        InterlockedExchange(&report->cutsceneGateFrame, ReadGlobal<LONG>(jp::frameCounter));
    auto& opening = report->startup.opening;
    if (opening.enabled && playbackFrame && !opening.firstSkipCheck)
        opening.firstSkipCheck = jp::Read(report->played) + 1;
    using PadCall = const BYTE* (__cdecl*)(int);
    return reinterpret_cast<PadCall>(jp::cutsceneSkipGate.target)(pad);
}

const BYTE* __cdecl ObserveCutsceneSkip() {
    if (controlStepping || playbackFrame)
        cutsceneSkipAccepted = true;
    if (jp::Read(report->controlActive)) {
        InterlockedExchange(&report->cutsceneAcceptedFrame, ReadGlobal<LONG>(jp::frameCounter));
        InterlockedIncrement(&report->cutsceneAcceptedCount);
    }
    auto& opening = report->startup.opening;
    if (opening.enabled && playbackFrame && !opening.acceptedSkip)
        opening.acceptedSkip = jp::Read(report->played) + 1;
    return GetPlayer();
}

void InstallCutsceneObserver() {
    constexpr BYTE clearStage[]{0xC7, 0x05, 0x9C, 0xD6, 0xA0, 0, 0, 0, 0, 0};
    constexpr BYTE running[]{0x80, 0x3D, 0xC2, 0xDA, 0xA0, 0, 0};
    constexpr BYTE camera[]{0x80, 0x3D, 0x25, 0x40, 0x6F, 0, 0};
    constexpr BYTE mode[]{0x0F, 0xB6, 0x05, 0x06, 0x17, 0x7E, 0, 0x6B, 0xC0, 0x73,
        0x66, 0x83, 0x3C, 0x85, 0x24, 0x18, 0x7E, 0, 0x11, 0x0F, 0x85, 0x72, 1, 0, 0,
        0x83, 0x3D, 0x9C, 0xD6, 0xA0, 0, 0};
    if (std::memcmp(reinterpret_cast<const void*>(0x4062A7), clearStage, sizeof clearStage) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(0x4062B1), running, sizeof running) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(0x406403), camera, sizeof camera) != 0 ||
        std::memcmp(reinterpret_cast<const void*>(0x40647C), mode, sizeof mode) != 0)
        return;
    LONG mask = 0;
    if (InstallTraceCall(jp::cutsceneSkipGate, reinterpret_cast<DWORD>(ObserveCutsceneGate)))
        mask |= 1;
    if (InstallTraceCall(jp::cutsceneSkipApplied, reinterpret_cast<DWORD>(ObserveCutsceneSkip)))
        mask |= 2;
    InterlockedExchange(&report->cutsceneHookMask, mask);
}

jp::CutsceneSkip ReadCutsceneSkip() {
    if (jp::Read(report->cutsceneHookMask) != 3 || ReadGlobal<BYTE>(jp::userPause) ||
        ReadGlobal<BYTE>(jp::codePause) || ReadGlobal<BYTE>(jp::menuActive))
        return jp::CutsceneSkip::Inactive;
    const bool running = ReadGlobal<BYTE>(jp::cutsceneRunning) != 0;
    const auto stage = ReadGlobal<DWORD>(jp::cutsceneLoadStage);
    if (!running && !stage)
        return jp::CutsceneSkip::Inactive;
    const auto camera = ReadGlobal<BYTE>(0x7E1706);
    const bool flyby = camera < 3 && ReadGlobal<WORD>(0x7E1824 + static_cast<DWORD>(camera) * 0x1CC) == 0x11;
    const bool finale = _strnicmp(reinterpret_cast<const char*>(0x7ECE10), "finale", sizeof("finale")) == 0;
    return jp::CutsceneSkipForNextUpdate(running, stage, ReadGlobal<BYTE>(0xA0DB47) != 0,
                                        ReadGlobal<BYTE>(0x6F4025) != 0, flyby, finale);
}

void PublishCutsceneSkip() {
    const auto status = static_cast<LONG>(ReadCutsceneSkip());
    if (status != jp::Read(report->cutsceneSkip)) {
        InterlockedExchange(&report->cutsceneSampleFrame, ReadGlobal<LONG>(jp::frameCounter));
        InterlockedExchange(&report->cutsceneSkip, status);
    }
}

void RecordStreamIo(DWORD site, LONG channel, LONG result, bool read, DWORD sector, DWORD sectors) {
    auto& trace = report->streamIo;
    if (read && site == jp::streamingNormalReadSite && !trace.firstNormalReadFrame)
        trace.firstNormalReadFrame = streamIoFrame;
    if (trace.count >= std::size(trace.events)) {
        ++trace.dropped;
        return;
    }
    auto& event = trace.events[trace.count++];
    event = {streamIoFrame, site, sector, sectors, channel, result, ReadGlobal<LONG>(streamingRequests), -1,
             {-1, -1, -1, -1}, ReadGlobal<BYTE>(streamingPriority), read};
    if (channel == 0 || channel == 1) {
        const auto offset = static_cast<DWORD>(channel) * streamingChannelStride;
        event.channelState = ReadGlobal<LONG>(streamingChannelState + offset);
        for (unsigned i = 0; i < std::size(event.models); ++i)
            event.models[i] = ReadGlobal<LONG>(streamingChannelModels + offset + i * 4);
    }
}

LONG __cdecl StreamIoStatus(LONG channel) {
    using StatusCall = LONG (__cdecl*)(LONG);
    const auto result = reinterpret_cast<StatusCall>(jp::cdStatusTarget)(channel);
    if (streamIoFrame)
        RecordStreamIo(reinterpret_cast<DWORD>(_ReturnAddress()) - 5, channel, result, false, 0, 0);
    return result;
}

LONG __cdecl StreamIoRead(LONG channel, void* buffer, DWORD sector, DWORD sectors) {
    using ReadCall = LONG (__cdecl*)(LONG, void*, DWORD, DWORD);
    const auto result = reinterpret_cast<ReadCall>(jp::cdReadTarget)(channel, buffer, sector, sectors);
    if (streamIoFrame)
        RecordStreamIo(reinterpret_cast<DWORD>(_ReturnAddress()) - 5, channel, result, true, sector, sectors);
    return result;
}

jp::StreamIoSelection* SampleStreamSelection(DWORD seekSector, LONG priorityOnly) {
    auto& trace = report->streamIo;
    if (trace.firstNormalReadFrame)
        return nullptr;
    auto entry = ReadGlobal<DWORD>(streamingRequestHead);
    if (entry == streamingRequestEnd) {
        ++trace.emptySelections;
        return nullptr;
    }
    if (trace.selectionCount >= std::size(trace.selections)) {
        ++trace.selectionsDropped;
        return nullptr;
    }
    auto& selection = trace.selections[trace.selectionCount++];
    selection.frame = streamIoFrame;
    selection.candidateCount = 0;
    selection.lastSector = ReadGlobal<DWORD>(cdLastSector);
    selection.seekSector = seekSector;
    selection.priorityOnly = priorityOnly;
    selection.requests = ReadGlobal<LONG>(streamingRequests);
    selection.priorityRequests = ReadGlobal<LONG>(streamingPriorityRequests);
    selection.loadingPriority = ReadGlobal<BYTE>(streamingPriority);
    selection.invalidQueue = false;
    while (entry != streamingRequestEnd && selection.candidateCount < std::size(selection.candidates)) {
        const auto offset = entry - streamingInfoBase;
        if (offset >= streamingInfoStride * streamingInfoCount || offset % streamingInfoStride != 0) {
            selection.invalidQueue = true;
            break;
        }
        selection.candidates[selection.candidateCount++] = {
            offset / streamingInfoStride, ReadGlobal<DWORD>(entry + 0x0C), ReadGlobal<DWORD>(entry + 0x10),
            ReadGlobal<BYTE>(entry + 8), ReadGlobal<BYTE>(entry + 9)};
        entry = ReadGlobal<DWORD>(entry);
    }
    selection.queueTruncated = !selection.invalidQueue && entry != streamingRequestEnd;
    return &selection;
}

LONG __cdecl StreamIoSelect(DWORD seekSector, LONG priorityOnly) {
    auto* selection = streamIoFrame ? SampleStreamSelection(seekSector, priorityOnly) : nullptr;
    using SelectCall = LONG (__cdecl*)(DWORD, LONG);
    const auto result = reinterpret_cast<SelectCall>(jp::streamingSelect.target)(seekSector, priorityOnly);
    if (selection)
        selection->selected = result;
    return result;
}

unsigned InstallStreamIoHooks() {
    static bool attempted;
    static unsigned mask;
    if (!attempted) {
        attempted = true;
        unsigned bit = 1;
        for (const auto site : jp::streamingStatusSites) {
            if (InstallTraceCall({site, jp::cdStatusTarget}, reinterpret_cast<DWORD>(StreamIoStatus)))
                mask |= bit;
            bit <<= 1;
        }
        for (const auto site : jp::streamingReadSites) {
            if (InstallTraceCall({site, jp::cdReadTarget}, reinterpret_cast<DWORD>(StreamIoRead)))
                mask |= bit;
            bit <<= 1;
        }
        // The selector prologue encodes the head of the pending request list.
        constexpr BYTE selector[]{0x53, 0x56, 0x8B, 0x35, 0x24, 0x57, 0x97, 0};
        if (CdLastSectorLayoutMatches() &&
            std::memcmp(reinterpret_cast<const void*>(jp::streamingSelect.target), selector, sizeof(selector)) == 0 &&
            InstallTraceCall(jp::streamingSelect, reinterpret_cast<DWORD>(StreamIoSelect)))
            mask |= jp::streamingSelectMask;
    }
    return mask;
}

bool PedStreamLayoutMatches() {
    constexpr BYTE countdown[]{0x83, 0x3D, 0x5C, 0x47, 0x6F, 0x00, 0x00, 0x0F, 0x8D};
    constexpr BYTE requestGate[]{0x83, 0x3D, 0x5C, 0x23, 0x97, 0x00, 0x05, 0x7D};
    return std::memcmp(reinterpret_cast<const void*>(0x40A630), countdown, sizeof countdown) == 0 &&
           std::memcmp(reinterpret_cast<const void*>(0x40F2A5), requestGate, sizeof requestGate) == 0;
}

bool InstallPedGateHook() {
    static const bool installed = PedStreamLayoutMatches() &&
        InstallTraceCall(jp::pedStreamingGate, reinterpret_cast<DWORD>(StreamingGate));
    return installed;
}

unsigned InstallPedStreamHooks() {
    static bool attempted;
    static unsigned installed;
    if (!attempted) {
        attempted = true;
        if (!PedStreamLayoutMatches())
            return 0;
        if (InstallPedGateHook())
            installed |= 1;
        if (InstallTraceCall(jp::pedStreamingUpdate, reinterpret_cast<DWORD>(StreamingZone)))
            installed |= 2;
        if (InstallTraceCall(jp::pedStreamingScene, reinterpret_cast<DWORD>(StreamingZone)))
            installed |= 4;
    }
    return installed;
}

void BeginPedStreamFrame(unsigned cursor) {
    auto& trace = report->pedStream;
    if (trace.mode == jp::PedStreamMode::Gate) {
        if (!cursor)
            trace.hookMask = InstallPedGateHook() ? 1 : 0;
        if (trace.hookMask && (cursor + 1 == trace.target || cursor + 1 == trace.secondTarget)) {
            streamingFrame = &trace.frames[cursor];
            *streamingFrame = {};
            streamingFrame->before.countdown = ReadGlobal<LONG>(pedStreamingCountdown);
            streamingFrame->before.channelError = ReadGlobal<LONG>(streamingChannelError);
        }
        return;
    }
    if (!cursor) {
        const bool boundaries = trace.mode == jp::PedStreamMode::Boundaries;
        if (!boundaries)
            trace.hookMask = InstallPedStreamHooks();
        if (boundaries ? PedStreamLayoutMatches() : trace.hookMask != 0) {
            trace.initial = ReadPedStreamState();
            trace.sampledInitial = true;
        }
    }
    if (trace.sampledInitial) {
        streamingFrame = &trace.frames[cursor];
        *streamingFrame = {};
        streamingFrame->sampleModels = cursor + 3 >= trace.target;
    }
}

void Invoke(jp::CallSite site, LONG marker) {
    order = (order << 4) | marker;
    reinterpret_cast<VoidCall>(site.target)();
}

void CallTimer(DWORD site) {
    auto& startup = report->startup;
    const bool traceStartup = playbackFrame && startup.started && report->played < jp::startupTimerFrames;
    auto* trace = observedRetailTimer;
    if (trace && !trace->capture)
        trace = nullptr;
    if (!trace && !traceStartup) {
        reinterpret_cast<VoidCall>(jp::timer.target)();
        return;
    }
    const auto index = trace ? trace->updates : 0;
    jp::StartupTimerEvent event{};
    if (traceStartup)
        event = {report->played, site, ReadGlobal<DWORD>(jp::frameCounter), 0,
                 ReadGlobal<DWORD>(jp::gameClock), 0, sampleVirtualClock};
    const auto previousSite = replayClockSite;
    if (replayClock)
        replayClockSite = site;
    reinterpret_cast<VoidCall>(jp::timer.target)();
    if (replayClock)
        replayClockSite = previousSite;
    if (trace && index < jp::retailTimerCapacity && trace->updates == index + 1) {
        auto& sample = trace->samples[index];
        sample.site = site;
        sample.frameAfter = ReadGlobal<DWORD>(jp::frameCounter);
        sample.msAfter = ReadGlobal<DWORD>(jp::gameClock);
        sample.timeStepBits = ReadGlobal<DWORD>(jp::timeStep);
    }
    if (!traceStartup)
        return;
    event.timerAfter = ReadGlobal<DWORD>(jp::frameCounter);
    event.msAfter = ReadGlobal<DWORD>(jp::gameClock);
    const auto count = jp::Read(startup.timerEventCount);
    if (count >= jp::startupTimerCapacity) {
        InterlockedIncrement(&startup.timerEventsDropped);
        return;
    }
    startup.timerEvents[count] = event;
    InterlockedExchange(&startup.timerEventCount, count + 1);
}

void __cdecl ExtraTimer() {
    if (GetCurrentThreadId() != report->gameThread) {
        reinterpret_cast<VoidCall>(jp::timer.target)();
        return;
    }
    CallTimer(reinterpret_cast<DWORD>(_ReturnAddress()) - 5);
    if (fixedFrontendClock) {
        *reinterpret_cast<volatile DWORD*>(jp::pauseClock) = fixedFrontendPauseTime;
        ++report->startup.menuExtraClockSamples;
    }
}

DWORD InstallStartupTimerHooks() {
    static bool attempted;
    static DWORD installed;
    if (!attempted) {
        attempted = true;
        for (unsigned i = 0; i < std::size(jp::startupTimerSites); ++i) {
            if (InstallTraceCall({jp::startupTimerSites[i], jp::timer.target}, reinterpret_cast<DWORD>(ExtraTimer)))
                installed |= 1UL << i;
        }
    }
    return installed;
}

void __cdecl Timer() {
    sampleVirtualClock = clockStep;
    order = (order << 4) | 2;
    CallTimer(jp::timer.address);
    sampleVirtualClock = false;
}
void __cdecl Pads() {
    ReseedConstantRng();
    Invoke(jp::pads, 4);
    controlsAfterPads = ReadGlobal<WORD>(jp::playerControlsDisabled);
    if (playbackFrame && !playbackApplied) {
        TransferInput(playbackFrame->input, true);
        playbackApplied = true;
    }
    if (controlStepping && !controlFrame.sampled) {
        if (controlReplaying) {
            controlFrame.input = report->controlReplayInput;
            TransferInput(controlFrame.input, true);
        } else {
            TransferInput(controlFrame.input);
            if (report->controlMouse.enabled) {
                jp::SetMouseAxes(controlFrame.input.mouseNew, static_cast<float>(report->controlMouse.x),
                                 static_cast<float>(report->controlMouse.y));
                // Seven button bytes and one alignment byte precede the retail axes.
                std::memcpy(reinterpret_cast<BYTE*>(jp::mouseNew) + 8,
                            controlFrame.input.mouseNew.data() + jp::mouseXOffset, 2 * sizeof(float));
            }
        }
        controlFrame.sampled = true;
    }
    CaptureInput(false);
    if (streamingFrame && report->pedStream.mode == jp::PedStreamMode::Boundaries && !streamingFrame->sampledAfterPads) {
        streamingFrame->before = ReadPedStreamState(streamingFrame->sampleModels);
        streamingFrame->sampledAfterPads = true;
    }
}
void __cdecl Process() { ReseedConstantRng(); Invoke(jp::process, 3); }
void __cdecl FrontendTimer() {
    Invoke(jp::frontendTimer, 2);
    if (fixedFrontendClock) {
        *reinterpret_cast<volatile DWORD*>(jp::pauseClock) = fixedFrontendPauseTime;
        ++report->startup.menuClockSamples;
    }
}

void AbortFixedMenu(LONG reason) {
    InterlockedExchange(&report->rngTraceActive, jp::RngTraceOff);
    InterlockedExchange(&report->command, jp::Run);
    InterlockedExchange(&report->playbackError, reason);
}

bool BuildFixedMenuInput(jp::StartupDiagnostic& startup, const jp::StartupMenuSelection& selection,
                         jp::InputStates& input) {
    if (startup.menuHeldKey)
        input.keyboardOld[startup.menuHeldKey] = 0xFF;
    startup.menuHeldKey = 0;

    const auto update = selection.update;
    const bool start = update == jp::startGameMenuUpdate || update == jp::startGameMenuUpdate - jp::menuNavigationLead;
    const bool newGame = update == jp::newGameMenuUpdate || update == jp::newGameMenuUpdate - jp::menuNavigationLead;
    if (!start && !newGame)
        return true;
    const bool confirm = update == jp::startGameMenuUpdate || update == jp::newGameMenuUpdate;
    auto& attempt = startup.menuAttempts[(start ? 0 : 2) + (confirm ? 1 : 0)];
    attempt = selection;
    if (selection.page != (start ? 29 : 1) || selection.fade != 255 || !selection.gameNotLoaded ||
        (newGame && startup.menuSelections != 1))
        return false;
    if (confirm) {
        if (selection.entry != 0)
            return false;
        startup.menuHeldKey = jp::keyboardEnter;
        ++startup.menuSelections;
    } else if (selection.entry != 0) {
        if (selection.entry != 1 || !selection.navigationAllowed)
            return false;
        startup.menuHeldKey = jp::keyboardUp;
    }
    if (startup.menuHeldKey) {
        input.keyboardNew[startup.menuHeldKey] = 0xFF;
        attempt.applied = true;
    }
    return true;
}

void __cdecl FrontendPads() {
    Invoke(jp::frontendPads, 4);
    auto& startup = report->startup;
    if (startup.fixedMenuWindow && jp::Read(report->command) == jp::FreshArmed) {
        jp::InputStates input{};
        const jp::StartupMenuSelection observed{startup.menuUpdates, *reinterpret_cast<const LONG*>(jp::menuPage),
            *reinterpret_cast<const LONG*>(jp::menuEntry), *reinterpret_cast<const LONG*>(jp::menuFade),
            *reinterpret_cast<const BYTE*>(jp::menuGameNotLoaded) != 0,
            *reinterpret_cast<const BYTE*>(jp::menuAllowNavigation) != 0, false};
        const bool accepted = BuildFixedMenuInput(startup, observed, input);
        TransferInput(input, true);
        if (!accepted)
            AbortFixedMenu(8);
    }
    CaptureInput(true);
}
constexpr DWORD addToPopulation = 0x53B330;
constexpr DWORD addPopulationSites[]{0x53E24B, 0x53DE76};
constexpr jp::CallSite findPedestrianSpawn{0x53BB9E, 0x437E70};
constexpr jp::CallSite findPedestrianSpawnGround{0x43851E, 0x4D4D10};
constexpr DWORD pedestrianSpawnNode = 0x7000D4;
unsigned populationHookMask;
thread_local jp::PopulationTrace* activePopulationTrace;

float __cdecl TracePedestrianSpawnGround(float x, float y, float z, BYTE* found) {
    using FindGround = float (__cdecl*)(float, float, float, BYTE*);
    const float height = reinterpret_cast<FindGround>(findPedestrianSpawnGround.target)(x, y, z, found);
    if (auto* search = activePathSearch) {
        ++search->groundChecks;
        search->groundHits += *found != 0;
        search->lastGroundPoint = {x, y, z};
        search->lastGroundHeight = height;
    }
    return height;
}

bool __fastcall TracePedestrianSpawn(const BYTE* paths, void*, float x, float y, float minVisible, float maxVisible,
                                    float minHidden, float maxHidden, std::array<float, 3>* position,
                                    int* nodeA, int* nodeB, float* fraction, const void* camera) {
    auto& trace = report->playbackRng;
    jp::PedestrianPathSearch* search = nullptr;
    constexpr BYTE pathPrologue[]{0x53, 0x56, 0x57, 0x55, 0x83, 0xEC, 0x70};
    static const bool knownPathLayout = std::memcmp(reinterpret_cast<const void*>(findPedestrianSpawn.target),
                                                    pathPrologue, sizeof pathPrologue) == 0;
    if (knownPathLayout && activePopulationTrace && trace.pathSearchCount < std::size(trace.pathSearches)) {
        search = &trace.pathSearches[trace.pathSearchCount++];
        search->entryNode = ReadGlobal<DWORD>(pedestrianSpawnNode);
        search->firstNode = ReadField<DWORD>(paths, 0x537F4);
        search->nodeCount = ReadField<DWORD>(paths, 0x537F8);
        search->center = {x, y};
        search->limits = {minVisible, maxVisible, minHidden, maxHidden};
        const auto* matrix = static_cast<const BYTE*>(camera ? camera : reinterpret_cast<const void*>(0x7E1EB0));
        for (unsigned row = 0; row < 4; ++row)
            for (unsigned axis = 0; axis < 3; ++axis)
                search->cameraMatrix[row * 3 + axis] = ReadField<DWORD>(matrix, row * 16 + axis * 4);
        unsigned plane = 0;
        for (const DWORD address : {0x97553Cu, 0xA0D688u, 0x7E1F48u, 0x7E1F4Cu, 0x7E1F54u,
                                    0x7E1F58u, 0x7E1F64u, 0x7E1F68u, 0x7E1F70u, 0x7E1F74u})
            search->frustum[plane++] = ReadGlobal<DWORD>(address);
        search->rngIndex = trace.count;
        activePathSearch = search;
    }
    using FindSpawn = bool (__thiscall*)(const BYTE*, float, float, float, float, float, float,
                                         std::array<float, 3>*, int*, int*, float*, const void*);
    const bool found = reinterpret_cast<FindSpawn>(findPedestrianSpawn.target)(
        paths, x, y, minVisible, maxVisible, minHidden, maxHidden, position, nodeA, nodeB, fraction, camera);
    if (search) {
        activePathSearch = nullptr;
        search->exitNode = ReadGlobal<DWORD>(pedestrianSpawnNode);
        search->rngCalls = trace.count - search->rngIndex;
        search->found = found;
        if (found) {
            search->position = *position;
            search->nodeA = *nodeA;
            search->nodeB = *nodeB;
        }
    }
    return found;
}

jp::PopulationSample ReadPopulationSample() {
    // JP AddToPopulation reads m_pWanted at 0x53B3D5 and its wanted level at 0x53B3DB.
    const auto wanted = ReadWanted(GetPlayerWanted());
    return {wanted.level, wanted.chaos, ReadGlobal<LONG>(streamingArea), ReadGlobal<LONG>(0xA0D6AC),
            ReadGlobal<BYTE>(0xA0DAF9), ReadGlobal<BYTE>(0xA0DB74)};
}

void __cdecl AddToPopulation(float minDistance, float maxDistance, float minOffscreen, float maxOffscreen) {
    if (auto* trace = activePopulationTrace) {
        if (trace->addCalls++ == 0) {
            trace->firstAddSite = reinterpret_cast<DWORD>(_ReturnAddress()) - 5;
            trace->firstAdd = ReadPopulationSample();
        }
    }
    using AddCall = void (__cdecl*)(float, float, float, float);
    reinterpret_cast<AddCall>(addToPopulation)(minDistance, maxDistance, minOffscreen, maxOffscreen);
}

void __cdecl Population(int allowGenerate) {
    populationBranch = allowGenerate;
    const auto mode = report->rngTraceActive;
    const bool capture = mode == jp::RngTracePlayback || (mode == jp::RngTraceStep && report->controlTraceRng);
    if (capture) {
        auto& trace = report->playbackRng.population;
        trace.entry = ReadPopulationSample();
        trace.allowGenerate = allowGenerate;
        trace.hookMask = populationHookMask;
        trace.observed = true;
        activePopulationTrace = &trace;
    }
    using PopulationCall = void (__cdecl*)(int);
    reinterpret_cast<PopulationCall>(jp::populationUnderBudget.target)(allowGenerate);
    if (capture) {
        activePopulationTrace->exit = ReadPopulationSample();
        activePopulationTrace = nullptr;
    }
}

// These four calls measure only the two workload budgets in JP CGame::Process.
// The retail comparisons and the work on both sides of each comparison stay in place.
constexpr jp::CallSite streamingBudgetBegin{0x4A3DB1, 0x4D0730};
constexpr jp::CallSite streamingBudgetEnd{0x4A3DC8, 0x4D0730};
constexpr jp::CallSite populationBudgetBegin{0x4A3E7D, 0x4D0730};
constexpr jp::CallSite populationBudgetEnd{0x4A3E97, 0x4D0730};

template<bool streaming, bool begin>
DWORD __cdecl ReadPopulationBudgetCycles() {
    using Counter = DWORD (__cdecl*)();
    const auto cycles = reinterpret_cast<Counter>(streamingBudgetBegin.target)();
    if (!controlledPopulationBudget)
        return cycles;
    const auto cyclesPerMs = reinterpret_cast<Counter>(0x4D0770)();
    if (!cyclesPerMs)
        return cycles;
    auto& start = streaming ? streamingBudgetStart : populationBudgetStart;
    if constexpr (begin) {
        start = cycles / cyclesPerMs;
        return cycles;
    } else {
        auto& observed = streaming ? populationBudget.streaming : populationBudget.population;
        const auto expected = streaming ? replayPopulationBudget.streaming : replayPopulationBudget.population;
        const auto live = cycles / cyclesPerMs - start;
        observed = live < 2 ? 1 : 2;
        if (!expected || observed == expected)
            return cycles;
        observed = expected;
        return (start + (expected == 1 ? 0 : 2)) * cyclesPerMs;
    }
}

bool WeaponInputHeld() {
    constexpr BYTE signature[]{0x66, 0x83, 0xB9, 0xF0, 0x00, 0x00, 0x00, 0x00, 0x74, 0x06, 0x31, 0xC0, 0xC3};
    if (std::memcmp(reinterpret_cast<const BYTE*>(jp::padGetWeapon), signature, sizeof signature) != 0)
        return false;
    using GetWeaponInput = int (__thiscall*)(const void*);
    return reinterpret_cast<GetWeaponInput>(jp::padGetWeapon)(reinterpret_cast<const void*>(jp::controllerNew)) != 0;
}

const jp::RetailMovieStep* ExpectedRetailStep() {
    if (controlReplaying)
        return &report->controlReplayRetail;
    return playbackFrame ? &playbackFrame->retail : nullptr;
}

constexpr DWORD retailClipLimit = 4 * 1024 * 1024;

bool RetailClipPath(char (&path)[MAX_PATH], std::uint64_t id) {
    const int written = id ? std::snprintf(path, sizeof path, "%s\\%016llx.rep", report->movieRetailPath,
                                          static_cast<unsigned long long>(id)) :
                             std::snprintf(path, sizeof path, "%s\\capture.tmp", report->movieRetailPath);
    return written > 0 && written < static_cast<int>(sizeof path);
}

std::uint64_t RetailClipHash(const char* path) {
    const HANDLE file = CreateFileA(path, GENERIC_READ, FILE_SHARE_READ, nullptr, OPEN_EXISTING,
                                    FILE_FLAG_SEQUENTIAL_SCAN, nullptr);
    if (file == INVALID_HANDLE_VALUE)
        return 0;
    const DWORD size = GetFileSize(file, nullptr);
    std::uint64_t hash = 14695981039346656037ULL;
    BYTE block[4096];
    DWORD left = size;
    while (left && size <= retailClipLimit) {
        DWORD count;
        const DWORD requested = (std::min)(left, static_cast<DWORD>(sizeof block));
        if (!ReadFile(file, block, requested, &count, nullptr) || count != requested)
            break;
        for (DWORD i = 0; i < count; ++i) {
            hash ^= block[i];
            hash *= 1099511628211ULL;
        }
        left -= count;
    }
    CloseHandle(file);
    return size && !left ? hash : 0;
}

std::uint64_t ArchiveRetailClip(const char* source) {
    const auto hash = RetailClipHash(source);
    char archive[MAX_PATH];
    if (!hash || !RetailClipPath(archive, hash))
        return 0;
    if (CopyFileA(source, archive, TRUE) || RetailClipHash(archive) == hash)
        return hash;
    return 0;
}

void __cdecl RetailReplay() {
    using ReplayCall = void (__cdecl*)();
    const auto update = reinterpret_cast<ReplayCall>(jp::retailReplayUpdate.target);
    if (!jp::Read(report->controlActive)) {
        update();
        return;
    }
    BYTE keys = 0;
    for (unsigned i = 0; i < 3; ++i) {
        const auto offset = static_cast<DWORD>(i * sizeof(WORD));
        if (ReadGlobal<WORD>(jp::keyboardNew + offset) && !ReadGlobal<WORD>(jp::keyboardOld + offset))
            keys |= static_cast<BYTE>(1u << i);
    }
    const auto before = ReadGlobal<BYTE>(jp::retailReplayMode);
    const auto timerBefore = ReadGlobal<DWORD>(jp::frameCounter);
    const auto msBefore = ReadGlobal<DWORD>(jp::gameClock);
    jp::InputStates observed;
    if (movieRetailUpdate)
        TransferInput(observed);
    update();
    const auto after = ReadGlobal<BYTE>(jp::retailReplayMode);
    if (movieRetailUpdate) {
        retailStep.modeBefore = before == jp::retailPlaybackMode ? jp::retailPlaybackMode : 0;
        retailStep.modeAfter = after == jp::retailPlaybackMode ? jp::retailPlaybackMode : 0;
        if (retailWriteOpened) {
            char scratch[MAX_PATH];
            if (RetailClipPath(scratch, 0)) {
                retailStep.savedClip = ArchiveRetailClip(scratch);
                DeleteFileA(scratch);
            }
        }
        // Older takes can contain a harmless F3 press without a clip event.
        if (const auto* expected = ExpectedRetailStep(); expected && !expected->Active() &&
            retailStep.files == jp::RetailMovieStep::read && !retailStep.openedClip &&
            !retailStep.modeBefore && !retailStep.modeAfter)
            retailStep = {};
        if (retailStep.Active()) {
            if (controlStepping && controlFrame.sampled) {
                controlFrame.inputMismatch = jp::InputDifferenceMask(controlFrame.input, observed);
                controlFrame.verified = controlKeysApplied && !controlFrame.inputMismatch &&
                    (!retailWriteOpened || retailStep.savedClip);
            } else if (playbackFrame && playbackApplied) {
                playbackVerified = !jp::InputDifferenceMask(playbackFrame->input, observed);
            }
        }
    }
    // F2 can write a clip while staying in live mode. Opening a clip only
    // starts a preview if the retail update actually enters playback.
    constexpr BYTE saveReplayKey = 1u << 1;
    if (controlStepping && !movieRetailUpdate && ((keys & saveReplayKey) ||
                           before == jp::retailPlaybackMode || after == jp::retailPlaybackMode))
        controlFrame.retailReplay = true;
    const jp::RetailReplayEvent event{timerBefore, ReadGlobal<DWORD>(jp::frameCounter),
        msBefore, ReadGlobal<DWORD>(jp::gameClock), before, after, keys, controlStepping};
    if (playbackFrame && report->retailTest.active) {
        const auto cursor = static_cast<std::size_t>(playbackFrame - report->inputs);
        if (cursor < std::size(report->retailTest.frames))
            report->retailTest.frames[cursor] = {event, true};
    }
    if (keys || before != after) {
        const auto count = jp::Read(report->retailReplayCount);
        if (count == static_cast<LONG>(std::size(report->retailReplayEvents))) {
            InterlockedIncrement(&report->retailReplayDropped);
            return;
        }
        report->retailReplayEvents[count] = event;
        InterlockedIncrement(&report->retailReplayCount);
    }
}

void* __cdecl RetailTestWrite(const char* path) {
    using WriteCall = void* (__cdecl*)(const char*);
    const auto write = reinterpret_cast<WriteCall>(jp::retailReplayWrite.target);
    auto& test = report->retailTest;
    if (movieRetailUpdate) {
        retailStep.files |= jp::RetailMovieStep::write;
        char scratch[MAX_PATH];
        if (!RetailClipPath(scratch, 0))
            return nullptr;
        const auto opened = write(scratch);
        retailWriteOpened = opened != nullptr;
        return opened;
    }
    if (!playbackFrame || !test.active)
        return write(path);
    const auto opened = write(test.clipPath);
    test.writeOpened = opened != nullptr;
    return opened;
}

void* __cdecl RetailTestRead(const char* path, const char* mode) {
    using ReadCall = void* (__cdecl*)(const char*, const char*);
    const auto read = reinterpret_cast<ReadCall>(jp::retailReplayRead.target);
    auto& test = report->retailTest;
    if (movieRetailUpdate) {
        retailStep.files |= jp::RetailMovieStep::read;
        const auto* expected = ExpectedRetailStep();
        auto id = expected ? expected->openedClip : report->controlRetailClip;
        if (!expected && !id && path)
            id = ArchiveRetailClip(path);
        char archive[MAX_PATH];
        if (!id || !RetailClipPath(archive, id) || RetailClipHash(archive) != id)
            return nullptr;
        const auto opened = read(archive, mode);
        if (opened)
            retailStep.openedClip = id;
        return opened;
    }
    if (!playbackFrame || !test.active)
        return read(path, mode);
    const auto opened = read(test.clipPath, mode);
    test.readOpened = opened != nullptr;
    return opened;
}

bool InstallRetailTestFileHooks() {
    static bool attempted;
    if (!attempted) {
        attempted = true;
        LONG mask = 0;
        if (InstallTraceCall(jp::retailReplayWrite, reinterpret_cast<DWORD>(RetailTestWrite)))
            mask |= 1;
        if (InstallTraceCall(jp::retailReplayRead, reinterpret_cast<DWORD>(RetailTestRead)))
            mask |= 2;
        InterlockedExchange(&report->retailReplayFileHooks, mask);
    }
    return jp::Read(report->retailReplayFileHooks) == 3;
}

void __cdecl World() {
    // The opening's separate script lock survives the cutscene skip, then
    // releases on a later update. Keep the actual world input for replay.
    const bool controlsReturned = controlsAfterPads == 0x80 && !ReadGlobal<WORD>(jp::playerControlsDisabled);
    if (playbackFrame && playbackApplied) {
        ++playbackWorldCalls;
        jp::InputStates observed;
        TransferInput(observed);
        if (!retailStep.Active())
            playbackVerified = jp::MatchesWorldInput(playbackFrame->input, observed, playbackFrame->worldInput,
                                                     cutsceneSkipAccepted, controlsReturned);
        if (report->startup.opening.enabled && !playbackVerified) {
            const auto& expected = playbackFrame->input;
            auto& failure = report->startup.opening.failure;
            failure.inputChannels |= jp::InputDifferenceMask(expected, observed);
            failure.observedEnterOld = observed.keyboardOld[jp::keyboardEnter];
            failure.observedEnterNew = observed.keyboardNew[jp::keyboardEnter];
        }
        jp::PlayerState sample;
        if (ReadPlaybackPlayer(sample))
            beforeWorld = sample.afterIdle;
        if (report->rngTraceActive == jp::RngTracePlayback)
            MarkRngWorld(beforeWorld);
        auto& stream = report->pedStream;
        const bool countdown = stream.mode == jp::PedStreamMode::Countdown && stream.sampledInitial;
        if (countdown) {
            const auto index = static_cast<unsigned>(playbackFrame - report->inputs);
            if (index < stream.limit)
                stream.countdowns[index] = ReadGlobal<LONG>(pedStreamingCountdown);
        }
        // The target update has completed its streaming work before this hook.
        if ((countdown || stream.mode == jp::PedStreamMode::Once) && !stream.sampledTarget &&
            playbackFrame == &report->inputs[stream.target - 1] && (countdown || PedStreamLayoutMatches())) {
            stream.targetState = ReadPedStreamState();
            stream.sampledTarget = true;
        }
    }
    if (controlStepping && controlFrame.sampled && !controlFrame.retailReplay && !retailStep.Active()) {
        jp::InputStates observed;
        TransferInput(observed);
        controlFrame.inputMismatch = jp::InputDifferenceMask(controlFrame.input, observed);
        // A native cutscene skip can clear inputs after Pads. Keep the authored
        // input for replay and verify what the original game passes to World.
        if (controlFrame.inputMismatch && (cutsceneSkipAccepted ||
            (controlsReturned && jp::MatchesInputRelease(controlFrame.input, observed))))
            controlFrame.worldInput = {jp::WorldInputDigest(observed), true};
        controlFrame.verified = controlKeysApplied && (!controlFrame.inputMismatch || controlFrame.worldInput.recorded) &&
            (!controlReplaying || controlFrame.worldInput == report->controlReplayWorldInput);
        controlFrame.fireHeld = WeaponInputHeld();
    }
    if (controlStepping && report->rngTraceActive == jp::RngTraceStep) {
        jp::WorldDiagnostic sample{};
        ReadRng(sample);
        controlFrame.rngWorldSeed = sample.rngSeed;
        controlFrame.rngWorldValid = sample.rngValid != 0;
        controlFrame.rngDrawsBeforeWorld = controlFrame.rngDraws;
        controlFrame.rngSeedCallsBeforeWorld = controlFrame.rngSeedCalls;
        if (report->controlTraceRng)
            MarkRngWorld(sample);
    }
    if (streamingFrame && report->pedStream.mode == jp::PedStreamMode::Boundaries && !streamingFrame->sampledBeforeWorld) {
        streamingFrame->after = ReadPedStreamState(streamingFrame->sampleModels);
        streamingFrame->sampledBeforeWorld = true;
    } else if (streamingFrame && report->pedStream.mode == jp::PedStreamMode::Gate && !streamingFrame->sampledBeforeWorld) {
        streamingFrame->after.countdown = ReadGlobal<LONG>(pedStreamingCountdown);
        streamingFrame->sampledBeforeWorld = true;
    }
    if (streamIoFrame)
        report->streamIo.priority[streamIoFrame - 1].beforeWorld = ReadGlobal<BYTE>(streamingPriority);
    if (observedRetailTimer && observedRetailTimer->capture) {
        observedRetailTimer->reachedWorld = true;
        observedRetailTimer->updatesBeforeWorld = observedRetailTimer->updates;
        observedRetailTimer->worldStepBits = ReadGlobal<DWORD>(jp::timeStep);
    }
    if (activeWantedStep && ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode) {
        activeWantedStep->beforeWorld = ReadWanted(GetPlayerWanted());
        activeWantedStep->reachedWorld = true;
    }
    TraceGameplay(jp::BeforeWorld);
    ReseedConstantRng();
    DWORD automobileProtection{};
    const bool tracingAutomobile = BeginAutomobilePhysicsTrace(automobileProtection);
    Invoke(jp::world, 5);
    if (tracingAutomobile)
        EndAutomobilePhysicsTrace(automobileProtection);
    TraceGameplay(jp::AfterWorld);
    InterlockedIncrement(&report->worldCalls);
    if (jp::Read(report->controlActive))
        InterlockedIncrement(&report->controlCursor);
}

void __cdecl Frontend() {
    auto& startup = report->startup;
    const bool fixedMenu = startup.fixedMenuWindow && jp::Read(report->command) == jp::FreshArmed;
    if (fixedMenu) {
        if (static_cast<LONG>(static_cast<DWORD>(jp::Read(report->commandDeadline)) - GetTickCount()) <= 0) {
            AbortFixedMenu(7);
        } else if (GetForegroundWindow() != startup.fixedMenuWindow) {
            if (!startup.menuUpdates) {
                Sleep(1);
                return;
            }
            AbortFixedMenu(9);
        } else if (startup.menuUpdates >= jp::fixedMenuUpdateLimit) {
            AbortFixedMenu(8);
        } else {
            const auto now = GetTickCount64();
            if (!startup.menuUpdates)
                startup.firstMenuTick = now;
            const auto deadline = startup.firstMenuTick + (1000ULL * startup.menuUpdates) / 30;
            if (now < deadline)
                Sleep(static_cast<DWORD>(deadline - now));
            ++startup.menuUpdates;
        }
    }
    if (jp::Read(report->command) == jp::FreshArmed && !jp::Read(startup.sawFrontend)) {
        startup.menuFrame = *reinterpret_cast<const DWORD*>(jp::frameCounter);
        startup.menuMs = *reinterpret_cast<const DWORD*>(jp::gameClock);
        jp::WorldDiagnostic rng{};
        ReadRng(rng);
        startup.menuSeed = rng.rngSeed;
        startup.menuSeedValid = rng.rngValid;
        InterlockedExchange(&startup.sawFrontend, 1);
        if (fixedMenu && (startup.menuFrame != 0 || !rng.rngValid || rng.rngSeed != jp::fixedMenuInitialSeed)) {
            AbortFixedMenu(10);
        } else if (rng.rngValid && jp::Read(report->rngTraceInstalled)) {
            startup.rngTracing = true;
            startup.rngChainMatched = true;
            expectedStartupSeed = rng.rngSeed;
            InterlockedExchange(&report->rngTraceActive, jp::RngTraceFresh);
        }
    }
    const bool control = jp::Read(report->controlActive) != 0;
    if (control) {
        InterlockedExchange(&report->controlParked, 0);
        const auto command = jp::Read(report->command);
        if (jp::IsClockStep(command) &&
            InterlockedCompareExchange(&report->command, jp::Freeze, command) == command)
            InterlockedIncrement(&report->controlInterrupted);
    }
    if (InterlockedCompareExchange(&report->command, control ? jp::Freeze : jp::Run, jp::Playback) == jp::Playback ||
        InterlockedCompareExchange(&report->command, jp::Run, jp::PlaybackArmed) == jp::PlaybackArmed) {
        CancelPlaybackRngTrace();
        InterlockedExchange(&report->playbackError, 1);
    }
    fixedFrontendClock = fixedMenu && jp::Read(report->command) == jp::FreshArmed;
    const auto pauseClock = reinterpret_cast<volatile DWORD*>(jp::pauseClock);
    if (fixedFrontendClock) {
        if (startup.menuUpdates == 1) {
            startup.menuClockOrigin = *pauseClock;
            startup.menuClockHooks = InstallStartupTimerHooks();
        }
        fixedFrontendPauseTime = jp::FrontendPauseTime(startup.menuClockOrigin, startup.menuUpdates);
    }
    order = 7;
    reinterpret_cast<VoidCall>(jp::frontend.target)();
    if (fixedFrontendClock) {
        fixedFrontendClock = false;
        startup.menuClockLast = *pauseClock;
        if (jp::Read(report->command) == jp::FreshArmed &&
            (startup.menuClockSamples != startup.menuUpdates || startup.menuClockLast != fixedFrontendPauseTime))
            AbortFixedMenu(11);
    }
    InterlockedExchange(&report->frontendOrder, (order << 4) | 6);
    InterlockedIncrement(&report->frontendCalls);
}

void __cdecl ObserveNewGameLoad() {
    reinterpret_cast<VoidCall>(jp::newGameLoad.target)();
    auto& startup = report->startup;
    auto& opening = startup.opening;
    if (opening.enabled && jp::Read(report->command) == jp::FreshArmed && startup.menuSelections == 2) {
        opening.loaded = true;
        opening.loadFrame = ReadGlobal<DWORD>(jp::frameCounter);
        opening.loadMs = ReadGlobal<DWORD>(jp::gameClock);
    }
}

void __cdecl ObserveGameplayPresent(void* camera) {
    reinterpret_cast<void (__cdecl*)(void*)>(jp::gameplayPresent.target)(camera);
    auto& opening = report->startup.opening;
    if (opening.enabled && playbackFrame && !opening.firstPresent)
        opening.firstPresent = jp::Read(report->played) + 1;
}

LONG CheckFreshStart(LONG command, bool paused, bool drawsFrame) {
    if (command != jp::FreshArmed || !jp::Read(report->startup.sawFrontend))
        return command;
    auto& startup = report->startup;
    auto& opening = startup.opening;
    const bool inactive = paused || ReadGlobal<BYTE>(jp::menuActive);
    if (opening.enabled) {
        if (!opening.loaded)
            return command;
        if (inactive || !drawsFrame || ReadGlobal<DWORD>(jp::platformGameState) != jp::platformPlayingGame) {
            ++opening.earlierIdles;
            return command;
        }
        opening.startFrame = ReadGlobal<DWORD>(jp::frameCounter);
        opening.startMs = ReadGlobal<DWORD>(jp::gameClock);
        if (opening.replayClock && (opening.startFrame != opening.clockStartFrame || opening.startMs != opening.clockStartMs)) {
            AbortFixedMenu(jp::openingClockBoundaryError);
            return jp::Run;
        }
        opening.startStage = ReadGlobal<DWORD>(jp::cutsceneLoadStage);
        opening.startsInCutscene = ReadGlobal<BYTE>(jp::cutsceneWorld) || ReadGlobal<BYTE>(jp::cutsceneRunning);
        opening.startsWithPlayer = GetPlayer() != nullptr;
        opening.startControlMask = ReadGlobal<WORD>(jp::playerControlsDisabled);
    } else {
        if (inactive)
            return command;
        if (ReadGlobal<BYTE>(jp::cutsceneWorld)) {
            ++startup.cutsceneIdles;
            return command;
        }
        if (ReadGlobal<WORD>(jp::playerControlsDisabled)) {
            ++startup.disabledIdles;
            return command;
        }
        if (!GetPlayer())
            return command;
    }
    if (startup.fixedMenuWindow && startup.menuSelections != 2) {
        AbortFixedMenu(8);
        return jp::Run;
    }
    const bool parkAtStart = opening.parkAfterPlayback && jp::Read(report->playbackCount) == 0;
    if (parkAtStart && !ReadPlaybackPlayer(report->playerBefore)) {
        AbortFixedMenu(2);
        return jp::Run;
    }
    const auto next = parkAtStart ? jp::Freeze : jp::Playback;
    if (InterlockedCompareExchange(&report->command, next, jp::FreshArmed) != jp::FreshArmed)
        return jp::Read(report->command);
    if (startup.rngTracing) {
        InterlockedExchange(&report->rngTraceActive, jp::RngTraceOff);
        jp::WorldDiagnostic rng{};
        ReadRng(rng);
        startup.rngChainMatched &= rng.rngValid && expectedStartupSeed == rng.rngSeed;
    }
    startup.timerHookMask = InstallStartupTimerHooks();
    startup.frontendCalls = jp::Read(report->frontendCalls);
    startup.worldCalls = jp::Read(report->worldCalls);
    InterlockedExchange(&report->commandDeadline, static_cast<LONG>(
        GetTickCount() + jp::PlaybackBudget(static_cast<DWORD>(jp::Read(report->playbackCount)))));
    InterlockedExchange(&startup.started, 1);
    if (parkAtStart)
        InterlockedExchange(&report->playbackDone, 1);
    return next;
}

void PaceContinuousStep(LONG epoch) {
    using Clock = std::chrono::steady_clock;
    constexpr auto interval = std::chrono::nanoseconds(1'000'000'000 / 30);
    static LONG currentEpoch = 0;
    static Clock::time_point nextUpdate;
    if (epoch != currentEpoch) {
        currentEpoch = epoch;
        nextUpdate = {};
    }
    const auto remaining = nextUpdate - Clock::now();
    if (remaining > Clock::duration::zero()) {
        static const std::unique_ptr<void, decltype(&CloseHandle)> timer(CreateWaitableTimerExW(nullptr, nullptr,
            CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_MODIFY_STATE | SYNCHRONIZE), CloseHandle);
        LARGE_INTEGER due{};
        due.QuadPart = -std::chrono::duration_cast<std::chrono::nanoseconds>(remaining).count() / 100;
        if (timer && due.QuadPart < 0 && SetWaitableTimer(timer.get(), &due, 0, nullptr, nullptr, FALSE)) {
            WaitForSingleObject(timer.get(), 50);
        } else if (remaining >= std::chrono::milliseconds(1)) {
            Sleep(static_cast<DWORD>(std::chrono::ceil<std::chrono::milliseconds>(remaining).count()));
        }
        while (Clock::now() < nextUpdate)
            YieldProcessor();
    }
    // Keep the next step a full interval away after a slow update.
    nextUpdate = Clock::now() + interval;
}

void __cdecl Idle(void* arg) {
    InterlockedIncrement(&report->idleCalls);
    populationBranch = -1;
    populationBudget = {};
    cutsceneSkipAccepted = false;
    controlsAfterPads = 0;
    retailStep = {};
    movieRetailUpdate = false;
    retailWriteOpened = false;
    auto command = jp::Read(report->command);
    auto control = jp::Read(report->controlActive);
    // Resume automatically if the controller exits unexpectedly during a proof.
    if (command != jp::Run &&
        static_cast<LONG>(static_cast<DWORD>(jp::Read(report->commandDeadline)) - GetTickCount()) <= 0) {
        InterlockedExchange(&report->command, jp::Run);
        InterlockedExchange(&report->controlActive, 0);
        InterlockedCompareExchange(&report->controlRestorePending, jp::RestoreIdle, jp::RestoreQueued);
        InterlockedExchange(&report->rngTraceActive, 0);
        InterlockedExchange(&report->controlForceSample, 0);
        control = 0;
        command = jp::Run;
    }
    command = CheckRestore(command);
    if (command != jp::Playback && report->rngTraceActive == jp::RngTracePlayback)
        CancelPlaybackRngTrace();
    const auto afterPlayback = control || report->startup.opening.parkAfterPlayback ? jp::Freeze : jp::Run;
    const bool paused = *reinterpret_cast<volatile BYTE*>(jp::userPause) ||
                        *reinterpret_cast<volatile BYTE*>(jp::codePause);
    command = CheckFreshStart(command, paused, arg != nullptr);
    if (!control || command == jp::Run)
        ResetKeyboardQueue();
    const bool controlUnavailable = control &&
        (paused || *reinterpret_cast<const BYTE*>(jp::menuActive));
    if (controlUnavailable && jp::IsClockStep(command) &&
        InterlockedCompareExchange(&report->command, jp::Freeze, command) == command) {
        InterlockedIncrement(&report->controlInterrupted);
        command = jp::Freeze;
    }
    if (!paused && (jp::IsClockStep(command) || command == jp::Playback) && !InstallClockHook()) {
        InterlockedIncrement(&report->clockRejected);
        if (command == jp::Playback) {
            InterlockedExchange(&report->command, afterPlayback);
            CancelPlaybackRngTrace();
            InterlockedExchange(&report->playbackError, 6);
            command = afterPlayback;
        } else {
            InterlockedExchange(&report->command, jp::Freeze);
            command = jp::Freeze;
        }
    }
    if (command == jp::Playback) {
        const auto cursor = jp::Read(report->played);
        const auto count = jp::Read(report->playbackCount);
        const bool openingPlayback = !control && report->startup.opening.enabled && jp::Read(report->startup.started);
        const bool unsupportedCutscene = ReadGlobal<BYTE>(jp::cutsceneWorld) &&
            (report->retailTest.active || jp::Read(report->cutsceneHookMask) != 3 ||
             (!openingPlayback && !ReadGlobal<BYTE>(jp::cutsceneRunning) &&
              !jp::IsCutsceneLoading(ReadGlobal<DWORD>(jp::cutsceneLoadStage))));
        if (cursor == 0 && report->previewWithoutBlur && !InstallPreviewBlurHook()) {
            InterlockedExchange(&report->command, afterPlayback);
            InterlockedExchange(&report->playbackError, jp::previewBlurHookError);
            command = afterPlayback;
        } else if (cursor == 0 && (report->retailTest.active || report->movieRetailEnabled) &&
                   !InstallRetailTestFileHooks()) {
            InterlockedExchange(&report->command, afterPlayback);
            InterlockedExchange(&report->playbackError, 10);
            command = afterPlayback;
        } else if (paused || *reinterpret_cast<const BYTE*>(jp::menuActive) || unsupportedCutscene ||
            cursor < 0 || cursor >= count || count > static_cast<LONG>(jp::captureLimit) ||
            (cursor == 0 && !ReadPlaybackPlayer(report->playerBefore))) {
            InterlockedExchange(&report->command, afterPlayback);
            CancelPlaybackRngTrace();
            InterlockedExchange(&report->playbackError, 1);
            command = afterPlayback;
        } else {
            playbackFrame = &report->inputs[cursor];
            playbackApplied = false;
            playbackVerified = false;
            playbackKeysApplied = false;
            playbackWorldCalls = 0;
            playbackClockSamples = 0;
            if (openingPlayback)
                report->startup.opening.failure = {};
            beforeWorld = {};
            auto& io = report->streamIo;
            if (static_cast<unsigned>(cursor) < io.limit) {
                if (!cursor) {
                    io.hookMask = InstallStreamIoHooks();
                    if (io.hookMask & jp::streamingSelectMask)
                        io.initialLastSector = ReadGlobal<DWORD>(cdLastSector);
                }
                streamIoFrame = static_cast<unsigned>(cursor) + 1;
                io.priority[cursor] = {ReadGlobal<BYTE>(streamingPriority), 0, 0};
            }
            auto& stream = report->pedStream;
            if (static_cast<unsigned>(cursor) < stream.limit) {
                if (stream.mode != jp::PedStreamMode::Countdown) {
                    BeginPedStreamFrame(static_cast<unsigned>(cursor));
                } else if (!cursor && PedStreamLayoutMatches()) {
                    stream.initial.countdown = ReadGlobal<LONG>(pedStreamingCountdown);
                    stream.sampledInitial = true;
                }
            }
            if (cursor == 0)
                BeginPlaybackRngTrace(1, report->playerBefore.afterIdle);
        }
    }
    if (command == jp::Freeze && !paused && !controlUnavailable) {
        if (control && report->missionAudioClock.pauseStreams && GetTickCount64() >= dialogueAudioUntil)
            UpdateDialogueStreamPause(true);
        if (control) {
            PublishControlBoundary();
            PublishCutsceneSkip();
        }
        InterlockedIncrement(&report->skipped);
        // Keep yielding to Windows when the ordinary frame limiter is bypassed.
        Sleep(1);
        return;
    }
    if (control)
        InterlockedExchange(&report->controlParked, 0);
    if (!paused && (command == jp::Step || jp::IsClockStep(command)))
        InterlockedCompareExchange(&report->command, jp::Freeze, command);
    clockStep = !paused && (jp::IsClockStep(command) || command == jp::Playback);
    controlStepping = control && !controlUnavailable && jp::IsClockStep(command);
    controlReplaying = controlStepping && command == jp::RecordedStep;
    movieRetailUpdate = report->movieRetailEnabled && (controlStepping || playbackFrame);
    const auto continuousEpoch = jp::Read(report->controlContinuousEpoch);
    const bool pacedStep = controlStepping && (continuousEpoch & 1);
    if (pacedStep)
        PaceContinuousStep(continuousEpoch);
    if (!clockStep)
        clockRemainder = 0;
    order = 1;
    if (controlStepping) {
        controlFrame = {};
        if (!controlReplaying && keyboardQueueOverflow) {
            ResetKeyboardQueue();
            InterlockedIncrement(&report->controlKeyOverflow);
            clockStep = controlStepping = false;
            return;
        }
        controlFrame.keyboardEvents = controlReplaying ? report->controlReplayKeys : queuedKeyboardEvents;
        ResetKeyboardQueue();
        BeginStepRngTrace();
    }
    jp::WantedStep wanted{};
    jp::MissionAudioStep missionAudio{};
    jp::EngineAudioStep engineAudio{};
    trackMissionAudioClock = control && report->missionAudioClock.count &&
        ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode;
    authoringDialogue = trackMissionAudioClock && report->missionAudioClock.pauseStreams &&
        controlStepping && !controlReplaying;
    if (trackMissionAudioClock)
        missionAudioFrame = static_cast<DWORD>(jp::Read(report->controlCursor));
    if ((controlStepping || (control && playbackFrame && !report->retailTest.active)) &&
        ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode) {
        wanted.captured = true;
        wanted.updateHooks = wantedHookMask;
        wanted.crimeHooks = crimeHookMask;
        wanted.entry = ReadWanted(GetPlayerWanted());
        activeWantedStep = &wanted;
        activeMissionAudio = &missionAudio;
        missionAudio.captured = report->missionAudioHooks == jp::missionAudioAllHooks;
        if (controlReplaying && report->controlReplayAudio.captured)
            expectedMissionAudio = &report->controlReplayAudio;
        else if (playbackFrame && report->missionAudioTraceFrames == jp::Read(report->playbackCount))
            expectedMissionAudio = &report->missionAudioTrace[playbackFrame - report->inputs];
        engineAudio.captured = report->engineAudioHook;
        if (engineAudio.captured)
            activeEngineAudio = &engineAudio;
        if (controlReplaying && report->controlReplayEngineAudio.captured)
            expectedEngineAudio = &report->controlReplayEngineAudio;
        else if (playbackFrame && report->engineAudioTraceFrames == jp::Read(report->playbackCount))
            expectedEngineAudio = &report->engineAudioTrace[playbackFrame - report->inputs];
    }
    if (controlStepping) {
        controlKeysApplied = ApplyKeyboardEvents(controlFrame.keyboardEvents);
    } else if (playbackFrame) {
        ResetKeyboardQueue();
        playbackKeysApplied = ApplyKeyboardEvents(playbackFrame->keyboardEvents);
    }
    const bool observeTimer = controlStepping || (playbackFrame && !report->retailTest.active);
    jp::RetailTimerStep timer{observeTimer ? ReadGlobal<DWORD>(jp::frameCounter) : 0};
    timer.capture = (control || (playbackFrame && report->startup.opening.enabled)) && observeTimer;
    if (timer.capture)
        InstallStartupTimerHooks();
    if (controlReplaying && report->controlReplayClock.count)
        replayClock = &report->controlReplayClock;
    else if (timer.capture && playbackFrame && report->clockTraceFrames == jp::Read(report->playbackCount))
        replayClock = &report->clockTrace[playbackFrame - report->inputs];
    if (observeTimer)
        observedRetailTimer = &timer;
    jp::GameplayTrace* const gameplayTrace = controlStepping ? &controlFrame.gameplayTrace :
        control && playbackFrame && !report->retailTest.active ? &report->playbackGameplay[playbackFrame - report->inputs] : nullptr;
    activeGameplayTrace = gameplayTrace;
    if (gameplayTrace && report->traceMissionScripts) {
        report->missionScriptHooks = InstallMissionScriptHooks();
        gameplayTrace->scripts.captured = (report->missionScriptHooks & 3) == 3;
    } else if (jp::Read(report->traceScriptCommands)) {
        // The command log needs the per-command hook even without a digests trace.
        report->missionScriptHooks = InstallMissionScriptHooks();
    }
    const auto rngMode = jp::Read(report->rngTraceActive);
    if (rngMode == jp::RngTracePlayback || (rngMode == jp::RngTraceStep && report->controlTraceRng))
        report->playbackRng.dustHook = InstallPedFootDustTrace();
    previewFadeThisFrame = false;
    previewFadeUpdate = control && (controlStepping || (playbackFrame && !report->retailTest.active)) &&
        jp::Read(report->previewWithoutFade) && ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode;
    if (previewFadeUpdate) {
        report->previewFadeSample = {};
        InstallPreviewFadeHooks();
    }
    const auto worldBeforeIdle = control ? jp::Read(report->worldCalls) : 0;
    if (report->missionAudioClock.pauseStreams) {
        UpdateDialogueStreamPause(false);
        // Let the physical stream run for one 30 Hz interval after a manual step.
        dialogueAudioUntil = GetTickCount64() + (clockStep ? 33 : 0);
    }
    controlledPopulationBudget = report->populationBudgetHooks && (controlStepping || playbackFrame);
    replayPopulationBudget = controlReplaying ? report->controlReplayBudget :
        playbackFrame ? playbackFrame->budget : jp::PopulationBudget{};
    reinterpret_cast<IdleCall>(jp::idle.target)(arg);
    controlledPopulationBudget = false;
    if (controlStepping)
        controlFrame.budget = populationBudget;
    trackMissionAudioClock = false;
    authoringDialogue = false;
    fadeRenderRngActive = false;
    previewFadeThisFrame = false;
    previewFadeUpdate = false;
    activeGameplayTrace = nullptr;
    activeWantedStep = nullptr;
    activeMissionAudio = nullptr;
    activeEngineAudio = nullptr;
    engineAudio.Finish(expectedEngineAudio);
    expectedEngineAudio = nullptr;
    if (expectedMissionAudio && missionAudio.mismatch == jp::MissionAudioMismatch::None &&
        (missionAudio.count != expectedMissionAudio->count || missionAudio.dropped)) {
        missionAudio.mismatch = jp::MissionAudioMismatch::Sequence;
        missionAudio.mismatchCall = missionAudio.count + 1;
    }
    expectedMissionAudio = nullptr;
    if (wanted.captured && ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode)
        wanted.afterIdle = ReadWanted(GetPlayerWanted());
    if (wanted.captured || (movieRetailUpdate && retailStep.Active())) {
        if (!wanted.captured) {
            missionAudio.captured = report->missionAudioHooks == jp::missionAudioAllHooks;
            engineAudio.captured = report->engineAudioHook;
        }
        if (controlStepping) {
            controlFrame.wanted = wanted;
            controlFrame.missionAudio = missionAudio;
            controlFrame.engineAudio = engineAudio;
        } else {
            report->playbackWanted[playbackFrame - report->inputs] = wanted;
            report->playbackMissionAudio[playbackFrame - report->inputs] = missionAudio;
            report->playbackEngineAudio[playbackFrame - report->inputs] = engineAudio;
        }
    }
    observedRetailTimer = nullptr;
    if (replayClock && !timer.clockTraceMismatch && timer.updates != replayClock->count)
        timer.clockTraceMismatch = timer.updates + 1;
    replayClock = nullptr;
    bool timerMatched = true;
    bool retailMatched = true;
    if (observeTimer) {
        const auto endFrame = ReadGlobal<DWORD>(jp::frameCounter);
        const bool retailClock = retailStep.modeBefore == jp::retailPlaybackMode ||
                                 retailStep.modeAfter == jp::retailPlaybackMode;
        timerMatched = timer.Matches(endFrame) || (retailClock && timer.ordered && timer.updates);
        if (retailStep.Active()) {
            retailStep.timerDelta = endFrame - timer.firstFrame;
            retailStep.endFrame = endFrame;
            retailStep.milliseconds = ReadGlobal<DWORD>(jp::gameClock);
        } else
            retailStep = {};
        if (const auto* expected = ExpectedRetailStep(); movieRetailUpdate && expected)
            retailMatched = *expected == retailStep;
        if (controlStepping) {
            controlFrame.retailTimer = timer;
            controlFrame.retailTimerMatched = timerMatched;
            controlFrame.retail = retailStep;
            controlFrame.verified &= retailMatched;
        } else {
            report->playbackRetail[playbackFrame - report->inputs] = retailStep;
            if (timer.capture)
                report->playbackTimers[playbackFrame - report->inputs] = timer;
            if (timerMatched)
                report->playbackExtraTimerTicks += endFrame - timer.firstFrame - 1;
            else
                report->playbackTimerMismatch = {timer.firstFrame, endFrame, timer.updates};
        }
    }
    streamingFrame = nullptr;
    if (streamIoFrame) {
        report->streamIo.priority[streamIoFrame - 1].afterIdle = ReadGlobal<BYTE>(streamingPriority);
        streamIoFrame = 0;
    }
    clockStep = false;
    if (controlStepping)
        EndStepRngTrace();
    if (controlStepping && controlFrame.verified) {
        jp::PlayerState state;
        if (ReadPlaybackPlayer(state)) {
            if (ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode)
                gameplayTrace->Store(jp::AfterIdle, state);
            controlFrame.gameplay = jp::GameplayDigest(state);
            controlFrame.rngSeed = state.afterIdle.rngSeed;
            controlFrame.rngValid = state.afterIdle.rngValid != 0;
        } else {
            controlFrame.verified = false;
        }
    }
    controlStepping = false;
    controlReplaying = false;
    InterlockedExchange(&report->idleOrder, (order << 4) | 6);
    InterlockedExchange(&report->timerFrames, *reinterpret_cast<volatile LONG*>(jp::frameCounter));
    InterlockedExchange(&report->milliseconds, *reinterpret_cast<volatile LONG*>(jp::gameClock));
    if (control)
        PublishCutsceneSkip();
    LONG scale, step;
    std::memcpy(&scale, reinterpret_cast<const void*>(jp::timeScale), sizeof scale);
    std::memcpy(&step, reinterpret_cast<const void*>(jp::timeStep), sizeof step);
    InterlockedExchange(&report->timeScaleBits, scale);
    InterlockedExchange(&report->timeStepBits, step);
    InterlockedIncrement(&report->completed);
    if (control && (command == jp::Run || playbackFrame) && jp::Read(report->liveTelemetryEnabled)) {
        const bool gameplay = !paused && !controlUnavailable && arg &&
            ReadGlobal<DWORD>(jp::platformGameState) == jp::platformPlayingGame;
        if (!gameplay || jp::Read(report->worldCalls) != worldBeforeIdle)
            PublishLiveTelemetry(gameplay, playbackFrame != nullptr);
    }
    // The controller can validate this sample and queue the next step before
    // the retail loop reaches its next frame. Manual steps still sample in Freeze.
    if (pacedStep && jp::Read(report->command) == jp::Freeze)
        PublishControlBoundary();
    if (playbackFrame) {
        playbackFrame = nullptr;
        const auto cursor = jp::Read(report->played);
        auto& state = report->playerAfter[cursor];
        const bool readyToSample = missionAudio.mismatch == jp::MissionAudioMismatch::None &&
            !engineAudio.mismatchCall && !timer.clockTraceMismatch && timerMatched && playbackVerified && retailMatched &&
            playbackKeysApplied && playbackWorldCalls == 1 && playbackClockSamples == 1;
        if (!readyToSample || !ReadPlaybackPlayer(state)) {
            if (report->startup.opening.enabled) {
                auto& failure = report->startup.opening.failure;
                failure.update = cursor + 1;
                failure.worldCalls = playbackWorldCalls;
                failure.clockSamples = playbackClockSamples;
                failure.padApplied = playbackApplied;
                failure.keysApplied = playbackKeysApplied;
                failure.inputMatched = playbackVerified;
                failure.timerMatched = timerMatched;
                failure.playerSampleAttempted = readyToSample;
                failure.userPause = ReadGlobal<BYTE>(jp::userPause) != 0;
                failure.codePause = ReadGlobal<BYTE>(jp::codePause) != 0;
                failure.menuActive = ReadGlobal<BYTE>(jp::menuActive) != 0;
                failure.cutsceneWorld = ReadGlobal<BYTE>(jp::cutsceneWorld) != 0;
                failure.controlMask = ReadGlobal<WORD>(jp::playerControlsDisabled);
            }
            InterlockedExchange(&report->command, afterPlayback);
            CancelPlaybackRngTrace();
            const auto error = missionAudio.mismatch != jp::MissionAudioMismatch::None ? jp::missionAudioTraceError :
                engineAudio.mismatchCall ? jp::engineAudioTraceError :
                timer.clockTraceMismatch ? jp::clockTraceError :
                !retailMatched ? jp::retailMovieTraceError : timerMatched ? 2L : 11L;
            InterlockedExchange(&report->playbackError, error);
        } else {
            if (gameplayTrace && ReadGlobal<BYTE>(jp::retailReplayMode) != jp::retailPlaybackMode)
                gameplayTrace->Store(jp::AfterIdle, state);
            state.beforeWorld = beforeWorld;
            state.budget = populationBudget;
            if (InterlockedCompareExchange(&report->rngTraceActive, jp::RngTraceOff, jp::RngTracePlayback) ==
                jp::RngTracePlayback) {
                FinishFrameRngTrace(state.afterIdle);
                if (report->traceFirstRngMismatch) {
                    const auto& expected = report->expectedRng[cursor];
                    report->foundRngMismatch = expected.valid &&
                        (!state.afterIdle.rngValid || expected.seed != state.afterIdle.rngSeed);
                }
            }
            if (cursor + 1 < jp::Read(report->playbackCount))
                BeginPlaybackRngTrace(static_cast<unsigned>(cursor) + 2, state.afterIdle);
            InterlockedIncrement(&report->verified);
            if (InterlockedIncrement(&report->played) == jp::Read(report->playbackCount)) {
                InterlockedExchange(&report->command, afterPlayback);
                InterlockedExchange(&report->playbackDone, 1);
            }
        }
    }
}

struct Hook {
    jp::CallSite site;
    void (*callback)();
    DWORD oldProtection;
};

bool Install() {
    const auto image = reinterpret_cast<const BYTE*>(GetModuleHandleW(nullptr));
    if (reinterpret_cast<DWORD>(image) != jp::imageBase)
        return false;
    const auto dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(image);
    const auto pe = reinterpret_cast<const IMAGE_NT_HEADERS*>(image + dos->e_lfanew);
    if (pe->FileHeader.Machine != IMAGE_FILE_MACHINE_I386 ||
        pe->FileHeader.TimeDateStamp != jp::timestamp)
        return false;
    constexpr BYTE readIndex[]{0x53, 0x8B, 0x0D, 0x18, 0xBB, 0x6D, 0x00, 0x51, 0xFF, 0x15};
    constexpr BYTE noAllocate[]{0x83, 0x7C, 0x24, 0x08, 0x00, 0x74, 0x3A};
    const auto lookup = reinterpret_cast<const BYTE*>(jp::rngTlsLookup);
    rngTlsLayout = std::memcmp(lookup, readIndex, sizeof readIndex) == 0 &&
                   std::memcmp(lookup + 0x10, noAllocate, sizeof noAllocate) == 0;
    const auto playerCall = reinterpret_cast<const BYTE*>(jp::playerLookup.address);
    DWORD playerDisplacement;
    std::memcpy(&playerDisplacement, playerCall + 1, sizeof playerDisplacement);
    if (playerCall[0] != 0xE8 ||
        jp::playerLookup.address + 5 + playerDisplacement != jp::playerLookup.target) {
        report->attachAddress = jp::playerLookup.address;
        report->attachObserved = playerDisplacement;
        return false;
    }
    std::array<Hook, 11> hooks{{
        {jp::idle, reinterpret_cast<VoidCall>(Idle), 0}, {jp::frontend, Frontend, 0},
        {jp::timer, Timer, 0}, {jp::process, Process, 0}, {jp::pads, Pads, 0},
        {jp::world, World, 0}, {jp::frontendTimer, FrontendTimer, 0},
        {jp::keyboardCheatInput, reinterpret_cast<VoidCall>(KeyboardCheatCharacter), 0},
        {jp::frontendPads, FrontendPads, 0},
        {jp::populationUnderBudget, reinterpret_cast<VoidCall>(Population), 0},
        {jp::populationOverBudget, reinterpret_cast<VoidCall>(Population), 0}
    }};
    for (const auto& hook : hooks) {
        const auto code = reinterpret_cast<const BYTE*>(hook.site.address);
        DWORD displacement;
        std::memcpy(&displacement, code + 1, sizeof displacement);
        const bool matches = code[0] == 0xE8 && hook.site.address + 5 + displacement == hook.site.target;
        if (!matches) {
            report->attachAddress = hook.site.address;
            report->attachObserved = displacement;
            return false;
        }
    }
    HMODULE pinned;
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                            GET_MODULE_HANDLE_EX_FLAG_PIN,
                            reinterpret_cast<LPCWSTR>(&Install), &pinned))
        return false;
    std::size_t ready = 0;
    for (; ready < hooks.size(); ++ready) {
        auto& hook = hooks[ready];
        if (!VirtualProtect(reinterpret_cast<void*>(hook.site.address), 5,
                            PAGE_EXECUTE_READWRITE, &hook.oldProtection)) {
            report->attachAddress = hook.site.address;
            report->attachObserved = GetLastError();
            break;
        }
    }
    if (ready == hooks.size()) {
        for (const auto& hook : hooks) {
            auto code = reinterpret_cast<BYTE*>(hook.site.address);
            DWORD displacement = reinterpret_cast<DWORD>(hook.callback) - hook.site.address - 5;
            std::memcpy(code + 1, &displacement, sizeof displacement);
        }
        FlushInstructionCache(GetCurrentProcess(), nullptr, 0);
    }
    const bool installed = ready == hooks.size();
    // Restore in reverse order because several call sites share a page.
    while (ready) {
        auto& hook = hooks[--ready];
        DWORD ignored;
        VirtualProtect(reinterpret_cast<void*>(hook.site.address), 5,
                       hook.oldProtection, &ignored);
    }
    if (installed) {
        report->gameThread = GetCurrentThreadId();
        jp::WorldDiagnostic rng{};
        ReadRng(rng);
        report->attachSeed = rng.rngSeed;
        report->attachSeedValid = rng.rngValid;
        InterlockedExchange(&report->rngTraceInstalled, InstallRngTrace() ? 1 : 0);
        for (unsigned i = 0; i < std::size(addPopulationSites); ++i)
            if (InstallTraceCall({addPopulationSites[i], addToPopulation}, reinterpret_cast<DWORD>(AddToPopulation)))
                populationHookMask |= 1U << i;
        if (InstallTraceCall(findPedestrianSpawn, reinterpret_cast<DWORD>(TracePedestrianSpawn))) {
            populationHookMask |= 4;
            if (InstallTraceCall(findPedestrianSpawnGround, reinterpret_cast<DWORD>(TracePedestrianSpawnGround)))
                populationHookMask |= 8;
        }
        for (unsigned i = 0; i < std::size(wantedUpdateSites); ++i)
            if (InstallTraceCall({wantedUpdateSites[i], updateWantedLevel}, reinterpret_cast<DWORD>(UpdateWantedLevel)))
                wantedHookMask |= 1U << i;
        for (unsigned i = 0; i < std::size(reportCrimeSites); ++i)
            if (InstallTraceCall({reportCrimeSites[i], reportCrimeNow}, reinterpret_cast<DWORD>(ReportCrimeNow)))
                crimeHookMask |= 1U << i;
        const Hook audioHooks[]{
            {missionAudioLoad, reinterpret_cast<VoidCall>(LoadMissionAudio), 0},
            {missionAudioLoaded, reinterpret_cast<VoidCall>(QueryMissionAudio<jp::MissionAudioAction::Loaded, missionAudioLoaded.target>), 0},
            {missionAudioPlay, reinterpret_cast<VoidCall>(ChangeMissionAudio<jp::MissionAudioAction::Play, missionAudioPlay.target>), 0},
            {missionAudioFinished, reinterpret_cast<VoidCall>(QueryMissionAudio<jp::MissionAudioAction::Finished, missionAudioFinished.target>), 0},
            {missionAudioClear, reinterpret_cast<VoidCall>(ChangeMissionAudio<jp::MissionAudioAction::Clear, missionAudioClear.target>), 0}
        };
        for (unsigned i = 0; i < std::size(audioHooks); ++i)
            if (InstallTraceCall(audioHooks[i].site, reinterpret_cast<DWORD>(audioHooks[i].callback)))
                report->missionAudioHooks |= 1U << i;
        report->engineAudioHook = InstallTraceCall(engineChannelUsed, reinterpret_cast<DWORD>(QueryEngineChannel));
        const bool streamBudgetBeginReady = InstallTraceCall(streamingBudgetBegin,
            reinterpret_cast<DWORD>(ReadPopulationBudgetCycles<true, true>));
        const bool streamBudgetEndReady = InstallTraceCall(streamingBudgetEnd,
            reinterpret_cast<DWORD>(ReadPopulationBudgetCycles<true, false>));
        const bool populationBudgetBeginReady = InstallTraceCall(populationBudgetBegin,
            reinterpret_cast<DWORD>(ReadPopulationBudgetCycles<false, true>));
        const bool populationBudgetEndReady = InstallTraceCall(populationBudgetEnd,
            reinterpret_cast<DWORD>(ReadPopulationBudgetCycles<false, false>));
        report->populationBudgetHooks = streamBudgetBeginReady && streamBudgetEndReady &&
            populationBudgetBeginReady && populationBudgetEndReady;
        // Check the initialized flag and the lookup of the stream handle by channel.
        constexpr BYTE streamStart[]{0x80, 0x79, 0x56, 0x00, 0x74, 0x17, 0x0F, 0xB6, 0x44,
                                     0x24, 0x04, 0x8B, 0x14, 0x85, 0x70, 0x56, 0x97, 0x00};
        report->missionAudioClockHook = std::memcmp(reinterpret_cast<const void*>(missionAudioStreamStart.target),
            streamStart, sizeof streamStart) == 0 &&
            InstallTraceCall(missionAudioStreamStart, reinterpret_cast<DWORD>(StartMissionAudioStream));
        report->missionAudioStatusHook = InstallTraceCall(missionAudioStreamPlaying,
            reinterpret_cast<DWORD>(MissionAudioStreamPlaying));
        InterlockedExchange(&report->retailReplayHook,
            InstallTraceCall(jp::retailReplayUpdate, reinterpret_cast<DWORD>(RetailReplay)) ? 1 : 0);
        InstallRetailTestFileHooks();
        InstallCutsceneObserver();
        auto& opening = report->startup.opening;
        if (opening.enabled) {
            if (InstallTraceCall(jp::newGameLoad, reinterpret_cast<DWORD>(ObserveNewGameLoad)))
                opening.hookMask |= 1;
            if (InstallTraceCall(jp::gameplayPresent, reinterpret_cast<DWORD>(ObserveGameplayPresent)))
                opening.hookMask |= 2;
            if (opening.hookMask != 3 || jp::Read(report->cutsceneHookMask) != 3)
                AbortFixedMenu(jp::openingHooksError);
        }
    }
    return installed;
}
}

extern "C" __declspec(dllexport) LRESULT CALLBACK ProbeMessage(int code, WPARAM wparam, LPARAM lparam) {
    if (code == HC_ACTION && !report) {
        wchar_t name[64];
        jp::MappingName(name, GetCurrentProcessId());
        HANDLE mapping = OpenFileMappingW(FILE_MAP_WRITE, FALSE, name);
        if (mapping) {
            report = static_cast<jp::Report*>(
                MapViewOfFile(mapping, FILE_MAP_WRITE, 0, 0, sizeof(jp::Report)));
            // Keep the named mapping alive after a successful install.
            if (!report || !Install()) {
                if (report) {
                    InterlockedExchange(&report->status, -1);
                    UnmapViewOfFile(report);
                    report = nullptr;
                }
                CloseHandle(mapping);
            } else {
                InterlockedExchange(&report->status, 1);
            }
        }
    }
    return CallNextHookEx(nullptr, code, wparam, lparam);
}
