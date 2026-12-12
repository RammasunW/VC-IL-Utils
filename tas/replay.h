#pragma once

#include <array>
#include <chrono>
#include <cstdint>
#include <iosfwd>
#include <optional>
#include <span>
#include <vector>

namespace tas {

// Fixed order in a movie. Each buffer uses the selected adapter's canonical layout.
enum InputChannel { KeyboardOld, KeyboardNew, MouseOld, MouseNew,
                    ControllerOld, ControllerNew, Frontend, ChannelCount };
using Inputs = std::array<std::vector<std::uint8_t>, ChannelCount>;
using Digest = std::array<std::uint8_t, 32>;

struct Settings {
    Digest executable;
    Digest configuration;
    Digest snapshot;
    std::uint32_t adapterSchema;
    bool operator==(const Settings&) const = default;
};

struct Frame {
    Inputs input;
    Digest gameplay;
};

struct Movie {
    Settings settings;
    std::uint64_t rerecords = 0;
    std::vector<Frame> frames;
};

inline constexpr std::size_t movieFrameLimit = 100'000;

class MovieReader {
public:
    explicit MovieReader(std::istream& stream);
    const Settings& GetSettings() const { return settings_; }
    std::uint64_t Rerecords() const { return rerecords_; }
    std::size_t FrameCount() const { return frameCount_; }
    Frame ReadFrame();
    void Finish();

private:
    std::istream& stream_;
    Settings settings_{};
    std::uint64_t rerecords_{};
    std::size_t frameCount_{}, remaining_{};
};

class MovieWriter {
public:
    MovieWriter(std::ostream& stream, const Settings& settings, std::uint64_t rerecords, std::size_t frameCount);
    void WriteFrame(const Frame& frame);
    void Finish() const;

private:
    std::ostream& stream_;
    std::size_t remaining_;
};

Movie ReadMovie(std::istream& stream);
void WriteMovie(std::ostream& stream, const Movie& movie);
bool Compare(std::ostream& log, const Movie& baseline, const Movie& candidate);
bool CompareFrames(std::ostream& log, std::span<const Frame> baseline, std::span<const Frame> candidate,
                   std::size_t firstFrame);

// Called on the game thread at the same outer boundary for each update.
struct Game {
    virtual ~Game() = default;
    // Consume exactly one update with the supplied unscaled time. The adapter
    // captures or substitutes inputs at the original consumption points.
    virtual Frame Update(std::uint64_t elapsedNs, std::uint64_t deltaNs,
                         const Inputs* playback) = 0;
    virtual Digest Save() = 0;
    virtual bool Load(const Digest& snapshot) = 0;
};

class Replay {
public:
    using Clock = std::chrono::steady_clock;
    enum class Mode { Record, Playback };
    struct Checkpoint { Digest state; std::uint64_t cursor; };

    Replay(Game& game, Movie movie, const Settings& active, Mode mode);
    void Pause();
    void Run(std::chrono::milliseconds interval);
    void Step();
    bool Tick(Clock::time_point now);
    Checkpoint Save();
    bool Restore(Checkpoint checkpoint);
    bool ForkRecording(Checkpoint checkpoint);
    const Movie& GetMovie() const { return movie_; }
    std::uint64_t Cursor() const { return cursor_; }
    // Zero-based index of the first differing update.
    std::optional<std::uint64_t> Desync() const { return desync_; }

private:
    bool LoadCheckpoint(Checkpoint checkpoint);
    Game& game_;
    Movie movie_;
    Mode mode_;
    std::uint64_t cursor_ = 0;
    std::optional<std::uint64_t> desync_;
    std::optional<Clock::time_point> lastUpdate_;
    std::chrono::milliseconds interval_{0};
    bool running_ = false;
    bool step_ = false;
    bool faulted_ = false;
    std::vector<Checkpoint> checkpoints_;
};

}
