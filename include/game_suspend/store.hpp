// The files suspended games lie in: one a game, in a folder of the port's own, never among the
// saves.
#pragma once

#include <chrono>
#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <map>
#include <optional>
#include <string>
#include <variant>
#include <vector>

namespace game_suspend {

enum class Packing {
  Compressed,
  /// Already small; stored as it is.
  Stored,
};

/// One piece of a state, whose owner reads what it wrote: a core's state, guest memory, threads.
struct Part {
  std::string name;
  std::uint32_t version{1};
  std::vector<std::byte> bytes;
  Packing packing{Packing::Compressed};
};

using Facts = std::map<std::string, std::string>;

struct State {
  /// The game it belongs to; names the file.
  std::string game;
  /// Small things to know before the game is up, such as its disc or title.
  Facts facts;
  std::vector<Part> parts;
};

/// What is known of a state without reading its parts.
struct Header {
  std::string game;
  Facts facts;
  std::chrono::system_clock::time_point written;
  /// Why it cannot be loaded by this build, for the player; empty when it can.
  std::string unusable;
  /// It was being loaded once and neither `Resume::done` nor `Resume::failed` came: that crashed.
  bool tried{false};
};

/// Why something could not be done, in words for the player.
struct Refusal {
  std::string reason;
};

class Store {
public:
  /// `writer` names everything a state depends on: the port's build, its core, the game files. A
  /// state of another writer is unusable.
  Store(std::filesystem::path folder, std::string writer);

  /// Every state there, the newest first. Reads headers alone.
  [[nodiscard]] std::vector<Header> states() const;
  [[nodiscard]] std::optional<Header> find(const std::string &game) const;

  /// Reads and checks all of it.
  [[nodiscard]] std::variant<State, Refusal> read(const std::string &game) const;

  /// To a new file, flushed, then renamed over the old one, which stays whole when this fails.
  std::optional<Refusal> write(const State &state) const;

  void clear(const std::string &game) const;

  /// Set before a state is loaded and taken back after; see `Header::tried`.
  void markTried(const std::string &game) const;
  void unmarkTried(const std::string &game) const;

private:
  std::filesystem::path folder_;
  std::string writer_;
};

} // namespace game_suspend
