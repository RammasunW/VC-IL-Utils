#define UNICODE
#define _UNICODE
#include "jp_input.h"
#include "jp_input_display.h"
#include "jp_movie.h"
#include "jp_movie_file.h"
#include "replay.h"

#include <filesystem>
#include <fstream>
#include <string>
#include <vector>

namespace {

struct Timeline {
    tas::Settings settings{};
    std::uint64_t rerecords = 0;
    std::vector<jp::InputSample> frames;
};

Timeline ReadTimeline(const std::filesystem::path& path) {
    if (std::filesystem::file_size(path) > jp::movieFileLimit)
        throw std::runtime_error("The movie exceeds the JP controller file limit.");
    std::ifstream file(path, std::ios::binary);
    if (!file)
        throw std::runtime_error("Could not open the movie.");
    tas::MovieReader reader(file);
    const auto schema = reader.GetSettings().adapterSchema;
    const auto frameLimit = schema == jp::draftMovieSchema ? jp::captureLimit : jp::authoringFrameLimit;
    if ((schema != jp::movieSchema && jp::BaseMovieSchema(schema) != jp::keyboardMovieSchema &&
         !jp::HasRecordedClock(schema) && schema != jp::draftMovieSchema) ||
        !reader.FrameCount() || reader.FrameCount() > frameLimit)
        throw std::runtime_error("Choose an exported JP Vice City movie or draft.");
    Timeline result{reader.GetSettings(), reader.Rerecords(), std::vector<jp::InputSample>(reader.FrameCount())};
    for (auto& frame : result.frames) {
        if (!jp::DecodeMovieInput(reader.ReadFrame(), frame, schema))
            throw std::runtime_error("The movie contains invalid JP frame input.");
    }
    reader.Finish();
    return result;
}

template <std::size_t Size>
void WriteHex(std::ostream& out, const std::array<std::uint8_t, Size>& bytes) {
    static constexpr char digits[] = "0123456789abcdef";
    for (const auto byte : bytes) {
        out.put(digits[byte >> 4]);
        out.put(digits[byte & 15]);
    }
}

void FixMouseAxes(jp::InputStates& input) {
    if (!jp::FiniteMouseAxes(input.mouseOld))
        jp::SetMouseAxes(input.mouseOld, 0.0f, 0.0f);
    if (!jp::FiniteMouseAxes(input.mouseNew))
        jp::SetMouseAxes(input.mouseNew, 0.0f, 0.0f);
}

} // namespace

int wmain(int argc, wchar_t** argv) {
    if (argc < 3) {
        std::fputs("Usage: extract-trace.exe movie.vctas output.tsv|.vctdraft [startFrame] [endFrame]\n", stderr);
        std::fputs("  Frame indices are 0-based; endFrame is exclusive. Defaults: start=59515, end=last frame.\n", stderr);
        std::fputs("  A .tsv output is a drive trace; a .vctdraft output is an input-only draft (max 1000 frames).\n", stderr);
        return 2;
    }
    try {
        const std::filesystem::path moviePath = argv[1];
        const std::filesystem::path outputPath = argv[2];
        auto timeline = ReadTimeline(moviePath);
        const std::size_t count = timeline.frames.size();
        const auto parse = [&](int index, std::size_t fallback) {
            if (argc <= index)
                return fallback;
            wchar_t* end = nullptr;
            const auto value = std::wcstoull(argv[index], &end, 10);
            if (!end || *end)
                throw std::runtime_error("Frame indices must be integers.");
            return static_cast<std::size_t>(value);
        };
        const std::size_t start = parse(3, 59515);
        const std::size_t end = parse(4, count);
        if (start >= count || end > count || start >= end)
            throw std::runtime_error("The frame range is outside the movie or empty.");

        const auto extension = outputPath.extension().wstring();
        const bool isDraft = _wcsicmp(extension.c_str(), L".vctdraft") == 0;
        if (isDraft && end - start > jp::captureLimit)
            throw std::runtime_error("A draft holds at most 1000 frames; split the range.");

        if (isDraft) {
            auto settings = timeline.settings;
            settings.adapterSchema = jp::draftMovieSchema;
            tas::Movie draft{settings, timeline.rerecords + 1, {}};
            draft.frames.reserve(end - start);
            for (std::size_t i = start; i < end; ++i) {
                auto input = timeline.frames[i].input;
                FixMouseAxes(input);
                draft.frames.push_back(jp::EncodeMovieFrame(input, {}, timeline.frames[i].keyboardEvents));
            }
            jp::WriteMovieFile(outputPath, draft, true);
            std::printf("Wrote draft with %zu frames (movie indices %zu..%zu) to %ls\n",
                        end - start, start, end - 1, outputPath.c_str());
        } else {
            std::ofstream out(outputPath, std::ios::binary);
            if (!out)
                throw std::runtime_error("Could not write the output file.");
            out << jp::inputHeader << '\n';
            jp::InputStates previousNew{};
            for (std::size_t i = start; i < end; ++i) {
                auto input = timeline.frames[i].input;
                if (i != start) {
                    input.keyboardOld = previousNew.keyboardNew;
                    input.mouseOld = previousNew.mouseNew;
                    input.controllerOld = previousNew.controllerNew;
                }
                FixMouseAxes(input);
                previousNew = input;
                out << (i - start) << "\tidle\t0\t0\t";
                WriteHex(out, input.keyboardOld);
                out.put('\t');
                WriteHex(out, input.keyboardNew);
                out.put('\t');
                WriteHex(out, input.mouseOld);
                out.put('\t');
                WriteHex(out, input.mouseNew);
                out.put('\t');
                WriteHex(out, input.controllerOld);
                out.put('\t');
                WriteHex(out, input.controllerNew);
                out.put('\n');
            }
            out.close();
            if (!out)
                throw std::runtime_error("Writing the trace failed.");
            std::printf("Wrote %zu frames (movie indices %zu..%zu) to %ls\n",
                        end - start, start, end - 1, outputPath.c_str());
            if (end - start > jp::captureLimit)
                std::printf("Note: the drive test replays at most %u frames per run; split this range to replay it all.\n",
                            jp::captureLimit);
        }

        std::wstring previous = L"\u2014";
        std::size_t changes = 0;
        for (std::size_t i = start; i < end; ++i) {
            const auto held = jp::KeyboardText(timeline.frames[i].input, jp::KeyChange::Held);
            if (held != previous) {
                std::wprintf(L"  frame %zu: %ls\n", i, held.empty() ? L"(none)" : held.c_str());
                previous = held;
                if (++changes >= 60) {
                    std::puts("  ... (further changes omitted)");
                    break;
                }
            }
        }
        return 0;
    } catch (const std::exception& error) {
        std::fprintf(stderr, "extract-trace: %s\n", error.what());
        return 1;
    }
}
