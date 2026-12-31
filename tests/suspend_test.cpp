// What a player would lose: a state that comes back wrong, an old one gone after a full disk, a
// damaged or foreign one loaded, a start that crashes again and again, a leave that hangs.
#include "game_suspend/keeper.hpp"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <fstream>
#include <thread>

using namespace game_suspend;
namespace fs = std::filesystem;
using namespace std::chrono_literals;

namespace {

void expect(bool holds, const char* what) {
    if (!holds) {
        std::fprintf(stderr, "FAILED: %s\n", what);
        std::exit(1);
    }
}

std::vector<std::byte> noise(std::size_t size, std::uint32_t seed) {
    std::vector<std::byte> bytes(size);
    for (std::byte& byte : bytes) {
        seed = seed * 1664525U + 1013904223U;
        byte = static_cast<std::byte>(seed >> 24U);
    }
    return bytes;
}

/// A game of 40 MB of memory given in pages, half of them empty, and a small packed block.
State stateOf(const std::string& game, std::uint32_t seed) {
    return {.game = game,
            .writer = "b",
            .facts = {{"title", "The Test"}, {"seed", std::to_string(seed)}},
            .parts = {Part{.name = "memory",
                           .version = 3,
                           .write =
                               [seed](Output& out) {
                                   for (std::uint32_t page = 0; page < 10000; ++page) {
                                       out.put(page % 2 == 0 ? noise(4096, seed + page)
                                                             : std::vector<std::byte>(4096));
                                   }
                               }},
                      blockPart("core", 1, noise(700'001, seed), Packing::Stored),
                      blockPart("nothing", 1, {})}};
}

void expectBack(Reading& reading, std::uint32_t seed, const char* what) {
    expect(reading.version("memory") == 3U && !reading.version("sound"), what);
    expect(reading.open("core") && reading.rest() == noise(700'001, seed), what);
    expect(reading.open("nothing") && reading.rest().empty(), what);
    expect(reading.open("memory"), what);
    std::vector<std::byte> page(4096);
    for (std::uint32_t at = 0; at < 10000; ++at) {
        expect(reading.get(page) == page.size(), what);
        expect(page == (at % 2 == 0 ? noise(4096, seed + at) : std::vector<std::byte>(4096)), what);
    }
    expect(reading.get(page) == 0, what);
}

fs::path stateFile(const fs::path& folder) {
    for (const fs::directory_entry& entry : fs::directory_iterator{folder}) {
        if (entry.path().extension() == ".suspended") {
            return entry.path();
        }
    }
    return {};
}

void aStateComesBackAsItWas(const fs::path& folder) {
    const Store store{folder, sameWriter("b")};
    expect(!store.write(stateOf("disc:one/two", 5)), "it is written");
    const auto header = store.find("disc:one/two");
    expect(header && header->facts.at("title") == "The Test" && header->unusable.empty() &&
               !header->tried,
           "its header is read alone");
    auto read = store.read("disc:one/two");
    expect(std::holds_alternative<Reading>(read), "it is read");
    expectBack(std::get<Reading>(read), 5, "every part is as it was");
    expect(fs::file_size(stateFile(folder)) < 23'000'000, "empty pages take no room");
}

void aFailedWriteLeavesTheOldOne(const fs::path& folder) {
    const Store store{folder, sameWriter("b")};
    expect(!store.write(stateOf("game", 1)), "the first is written");
    State broken = stateOf("game", 2);
    broken.parts.push_back({.name = "gone", .write = [](Output&) {
                                throw std::runtime_error{"The game is gone."};
                            }});
    const auto refused = store.write(broken);
    expect(refused && refused->reason == "The game is gone.", "the second fails and says why");
    auto read = store.read("game");
    expect(std::holds_alternative<Reading>(read), "the first is still there");
    expectBack(std::get<Reading>(read), 1, "and whole");
    expect(std::distance(fs::directory_iterator{folder}, fs::directory_iterator{}) == 1,
           "nothing of the second is left");
}

void aDamagedOrForeignOneIsRefused(const fs::path& folder) {
    const Store store{folder, sameWriter("b")};
    expect(!store.write(stateOf("game", 1)), "it is written");
    const Store newer{folder, sameWriter("another")};
    expect(!newer.find("game")->unusable.empty() &&
               std::holds_alternative<Refusal>(newer.read("game")),
           "another build does not load it");
    const fs::path file = stateFile(folder);
    const auto size = fs::file_size(file);
    {
        std::fstream out{file, std::ios::in | std::ios::out | std::ios::binary};
        out.seekp(static_cast<std::streamoff>(size / 2));
        out.put('x').put('y').put('z');
    }
    expect(std::holds_alternative<Refusal>(store.read("game")), "a changed one is refused");
    fs::resize_file(file, size / 3);
    expect(std::holds_alternative<Refusal>(store.read("game")), "so is one cut short");
    fs::resize_file(file, 5);
    expect(std::holds_alternative<Refusal>(store.read("game")),
           "and one with hardly anything in it");
    const State named = stateOf("a game: 1", 2);
    expect(!store.write(named), "one is written under a name with other signs");
    fs::resize_file(folder / "a%20game%3a%201.suspended", 5);
    std::ofstream{folder / "game.suspended.new"}.put('x');
    const std::vector<Header> left = store.states();
    expect(left.size() == 2 && !left[0].unusable.empty() && !left[1].unusable.empty(),
           "both are told of as unusable");
    for (const Header& header : left) {
        store.clear(header.game);
    }
    expect(fs::is_empty(folder), "and cleared, with what an ended write left");
}

void aCrashWhileLoadingIsNotRepeated(const fs::path& folder) {
    const auto take = [](auto) {
        return Taken{stateOf("game", 1)};
    };
    {
        Keeper keeper{Store{folder, sameWriter("b")}, take};
        keeper.service();
        expect(keeper.leave(1s).kept == Left::Kept::Now, "the game is left");
    }
    {
        Keeper keeper{Store{folder, sameWriter("b")}, take};
        expect(keeper.automaticStart().has_value(), "the next start goes on from there");
        expect(std::holds_alternative<Resume>(keeper.resume("game")), "and the port dies loading");
    }
    Keeper keeper{Store{folder, sameWriter("b")}, take};
    expect(!keeper.automaticStart(), "the start after that does not try it by itself");
    auto resume = keeper.resume("game");
    expect(std::holds_alternative<Resume>(resume), "the player still can");
    expectBack(std::get<Resume>(resume).reading(), 1, "and gets it whole");
    std::get<Resume>(resume).done();
    expect(!stateFile(folder).has_filename(), "once it went on, the file is gone");
}

/// A game on a thread of its own, which `answer` speaks for.
class Playing {
  public:
    Playing(const fs::path& folder, Take answer)
        : keeper{Store{folder, sameWriter("b")}, std::move(answer)}, thread_{[this] {
              while (!over_) {
                  keeper.service();
                  serviced = true;
                  std::this_thread::sleep_for(1ms);
              }
          }} {
        while (!serviced) {
            std::this_thread::yield();
        }
    }
    ~Playing() {
        over_ = true;
        thread_.join();
    }
    Keeper keeper;
    std::atomic<bool> serviced{false};

  private:
    std::atomic<bool> over_{false};
    std::thread thread_;
};

void aLeaveWaitsForTheGame(const fs::path& folder) {
    std::atomic<int> frames{0};
    Playing game{folder, [&frames](auto) {
                     return ++frames < 5 ? Taken{NotYet{}} : Taken{stateOf("game", 9)};
                 }};
    expect(game.keeper.leave(10s).kept == Left::Kept::Now && frames == 5,
           "a leave waits until the game can");
    expect(stateFile(folder).has_filename(), "the file is there when it returns");
    game.keeper.returned();
    expect(!stateFile(folder).has_filename(), "and goes when the player comes back");
}

void aLeaveFallsBackToTheEarlierOne(const fs::path& folder) {
    Playing game{folder, [](auto) {
                     return Taken{NotNow{"A movie plays."}};
                 }};
    const Left nothing = game.keeper.leave(10s);
    expect(nothing.kept == Left::Kept::Nothing && nothing.reason == "A movie plays.",
           "with none handed over there is nothing");
    expect(!game.keeper.keep(stateOf("game", 4)), "one is handed over before the movie");
    expect(!stateFile(folder).has_filename(), "it is no suspended game yet");
    std::string told = "nothing";
    std::atomic<bool> answered{false};
    game.keeper.suspend([&](const std::string& refused) {
        told = refused;
        answered = true;
    });
    while (!answered) {
        std::this_thread::yield();
    }
    expect(told == "A movie plays." && !stateFile(folder).has_filename(),
           "Suspend game never takes the earlier one");
    expect(game.keeper.leave(10s).kept == Left::Kept::Earlier, "a leave does");
    auto read = Store{folder, sameWriter("b")}.read("game");
    expect(std::holds_alternative<Reading>(read), "it can be read");
    expectBack(std::get<Reading>(read), 4, "and is whole");
}

void aGameThatNeverCanDoesNotHang(const fs::path& folder) {
    Playing game{folder, [](auto) {
                     return Taken{NotYet{}};
                 }};
    const auto start = std::chrono::steady_clock::now();
    expect(game.keeper.leave(100ms).kept == Left::Kept::Nothing, "nothing is kept");
    expect(std::chrono::steady_clock::now() - start < 5s, "and the leave ends in time");
}

void aLeaveInTheMiddleOfAFrame(const fs::path& folder) {
    bool between = false;
    const auto take = [&between](std::chrono::steady_clock::time_point deadline) {
        expect(deadline > std::chrono::steady_clock::now(), "take knows how long it has");
        return between ? Taken{stateOf("game", 6)} : Taken{NotYet{}};
    };
    Keeper keeper{Store{folder, sameWriter("b")}, take};
    keeper.service();
    expect(keeper.leave(10s).kept == Left::Kept::Nothing,
           "on the game's own thread nothing is waited for");
    expect(!keeper.keep(stateOf("game", 4)) && keeper.leave(10s).kept == Left::Kept::Earlier,
           "and the earlier one is taken at once");
    keeper.askLeave(10s);
    between = true;
    keeper.service();
    expect(keeper.endLeave().kept == Left::Kept::Now, "the frame ends first, then it is taken");
    auto resume = keeper.resume("game");
    std::get<Resume>(resume).failed();
    expect(!keeper.automaticStart() && stateFile(folder).has_filename(),
           "one that failed stays, and is not tried again by itself");
}

} // namespace

/// Its files go into the folder it runs in, and are gone afterwards.
int main() {
    const fs::path root = fs::current_path() / "suspend-test-files";
    fs::remove_all(root);
    aStateComesBackAsItWas(root / "back");
    aFailedWriteLeavesTheOldOne(root / "failed");
    aDamagedOrForeignOneIsRefused(root / "damaged");
    aCrashWhileLoadingIsNotRepeated(root / "crash");
    aLeaveWaitsForTheGame(root / "leave");
    aLeaveFallsBackToTheEarlierOne(root / "earlier");
    aGameThatNeverCanDoesNotHang(root / "never");
    fs::remove_all(root);
    std::puts("ok");
    return 0;
}
