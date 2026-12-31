// The files suspended games lie in: one a game, in a folder of the port's own, never among the
// saves.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <map>
#include <memory>
#include <optional>
#include <span>
#include <string>
#include <variant>
#include <vector>

namespace game_suspend {

/// Why something could not be done, in words for the player.
struct Refusal {
    std::string reason;
};

enum class Packing : std::uint8_t {
    Compressed,
    /// Already small; stored as it is.
    Stored,
};

/// Where a part's owner writes it, in pieces of any size. Nothing of it is held in memory.
class Output {
  public:
    virtual ~Output() = default;
    virtual void put(std::span<const std::byte> bytes) = 0;
};

/// One piece of a state, whose owner reads what it wrote: a core's state, guest memory, threads.
struct Part {
    std::string name;
    std::uint32_t version{1};
    Packing packing{Packing::Compressed};
    /// Called while the game stands still. May throw; the state is then not written.
    std::function<void(Output&)> write;
};

/// A part that is one block of memory already.
[[nodiscard]] Part blockPart(std::string name, std::uint32_t version, std::vector<std::byte> bytes,
                             Packing packing = Packing::Compressed);

using Facts = std::map<std::string, std::string>;

struct State {
    /// The game it belongs to; names the file.
    std::string game;
    /// What wrote it and what it depends on, for the port's own check: a core's revision, the game
    /// files, or only the name of a format whose parts have versions.
    std::string writer;
    /// Small things to know before the game is up, such as its disc or title.
    Facts facts;
    std::vector<Part> parts;
};

/// What is known of a state without reading its parts.
struct Header {
    std::string game;
    std::string writer;
    Facts facts;
    std::chrono::system_clock::time_point written;
    /// Why it cannot be loaded by this build, for the player; empty when it can.
    std::string unusable;
    /// It was being loaded once and that did not end well: it failed, or the port crashed on the
    /// way.
    bool tried{false};
};

/// Why this build cannot load a state, for the player; empty when it can.
using Check = std::function<std::string(const Header& header)>;
/// Only what the same writer wrote.
[[nodiscard]] Check sameWriter(std::string writer);

/// A state being read. Its file was read and checked once as a whole before this was given.
class Reading {
  public:
    Reading(Reading&&) noexcept;
    Reading& operator=(Reading&&) noexcept;
    Reading(const Reading&) = delete;
    Reading& operator=(const Reading&) = delete;
    ~Reading();

    [[nodiscard]] const Header& header() const;
    /// The version the part `name` was written with; nothing when there is no such part.
    [[nodiscard]] std::optional<std::uint32_t> version(const std::string& name) const;
    /// Goes to the start of the part `name`; false when there is none.
    bool open(const std::string& name);
    /// The next bytes of the open part; fewer than asked only at its end. Throws when the disk
    /// fails.
    std::size_t get(std::span<std::byte> into);
    /// All that is left of the open part.
    [[nodiscard]] std::vector<std::byte> rest();

  private:
    friend class Store;
    struct Data;
    explicit Reading(std::unique_ptr<Data> data);
    std::unique_ptr<Data> data_;
};

class Store {
  public:
    Store(std::filesystem::path folder, Check check);

    /// Every state there, the newest first. Reads headers alone; one whose header is damaged comes
    /// last, with its game and why it is unusable, so that it can be told of and cleared.
    [[nodiscard]] std::vector<Header> states() const;
    [[nodiscard]] std::optional<Header> find(const std::string& game) const;

    [[nodiscard]] std::variant<Reading, Refusal> read(const std::string& game) const;

    /// To a new file, flushed, then renamed over the old one, which stays whole when this fails.
    [[nodiscard]] std::optional<Refusal> write(const State& state) const;
    void clear(const std::string& game) const;

    /// A state beside the game's own, which `states` does not show until it takes that one's place.
    [[nodiscard]] std::optional<Refusal> writeAside(const State& state) const;
    [[nodiscard]] bool useAside(const std::string& game) const;
    void clearAside(const std::string& game) const;

    /// Set before a state is loaded and taken back after; see `Header::tried`.
    void markTried(const std::string& game) const;
    void unmarkTried(const std::string& game) const;

  private:
    [[nodiscard]] std::filesystem::path fileOf(const std::string& game, const char* ending) const;
    [[nodiscard]] std::optional<Refusal> writeTo(const std::filesystem::path& file,
                                                 const State& state) const;
    std::filesystem::path folder_;
    Check check_;
};

} // namespace game_suspend
