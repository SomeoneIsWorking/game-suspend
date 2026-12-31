#include "game_suspend/keeper.hpp"

#include <atomic>
#include <condition_variable>
#include <mutex>
#include <thread>
#include <utility>

namespace game_suspend {

struct Resume::Data {
    Store store;
    std::string game;
    std::unique_ptr<Reading> reading;
};

Resume::Resume(std::unique_ptr<Data> data) : data_{std::move(data)} {
}
Resume::Resume(Resume&&) noexcept = default;
Resume& Resume::operator=(Resume&&) noexcept = default;
Resume::~Resume() = default;

Reading& Resume::reading() {
    return *data_->reading;
}

void Resume::done() {
    // Windows removes no open file.
    data_->reading.reset();
    data_->store.clear(data_->game);
}

void Resume::failed() {
    data_->reading.reset();
}

struct Keeper::Data {
    using Clock = std::chrono::steady_clock;
    static constexpr std::chrono::seconds longestSuspend{15};
    static constexpr const char* tooLate = "The game did not come to a place where it can stop.";

    Data(Store given, Take taker) : store{std::move(given)}, take{std::move(taker)} {
    }

    /// Why there is no new state on disk, or empty; nothing while the game has to go on first.
    std::optional<std::string> takeAndWrite(Clock::time_point deadline) {
        if (!unavailable.empty()) {
            return unavailable;
        }
        const Taken taken = take(deadline);
        if (std::holds_alternative<NotYet>(taken)) {
            return std::nullopt;
        }
        if (const auto* notNow = std::get_if<NotNow>(&taken)) {
            return notNow->reason;
        }
        const State& state = std::get<State>(taken);
        if (const std::optional<Refusal> refused = store.write(state)) {
            return refused->reason;
        }
        game = state.game;
        return std::string{};
    }

    void ask(std::chrono::milliseconds limit) {
        left.reset();
        leaveBy = Clock::now() + limit;
        wanted.store(true, std::memory_order_release);
    }

    Left endLeave() {
        leaveBy.reset();
        const std::string refused = std::exchange(left, {}).value_or(tooLate);
        if (refused.empty()) {
            return {.kept = Left::Kept::Now, .reason = {}};
        }
        if (kept.empty() || !store.useAside(kept)) {
            return {.kept = Left::Kept::Nothing, .reason = refused};
        }
        game = std::exchange(kept, {});
        return {.kept = Left::Kept::Earlier, .reason = refused};
    }

    Store store;
    Take take;
    /// Something is asked of `service`.
    std::atomic<bool> wanted{false};
    std::atomic<std::thread::id> gameThread{};
    std::mutex mutex;
    std::condition_variable answered;
    std::string unavailable;
    /// A leave that waits, and what came of it.
    std::optional<Clock::time_point> leaveBy;
    std::optional<std::string> left;
    std::function<void(const std::string&)> told;
    Clock::time_point suspendBy;
    /// The game whose state lies aside; empty when none does.
    std::string kept;
    /// The game of the last state written.
    std::string game;
};

Keeper::Keeper(Store store, Take take)
    : data_{std::make_unique<Data>(std::move(store), std::move(take))} {
}
Keeper::~Keeper() = default;

void Keeper::service() {
    data_->gameThread.store(std::this_thread::get_id(), std::memory_order_relaxed);
    if (!data_->wanted.load(std::memory_order_acquire)) {
        return;
    }
    std::function<void(const std::string&)> told;
    std::optional<std::string> outcome;
    {
        const std::lock_guard lock{data_->mutex};
        if (data_->leaveBy || data_->told) {
            outcome = data_->takeAndWrite(data_->leaveBy.value_or(data_->suspendBy));
            const bool over = !data_->leaveBy && Data::Clock::now() > data_->suspendBy;
            if (!outcome && !over) {
                return;
            }
        }
        data_->wanted = false;
        if (data_->leaveBy) {
            data_->left = outcome;
            data_->answered.notify_all();
        }
        told = std::exchange(data_->told, {});
    }
    if (told) {
        told(outcome.value_or(Data::tooLate));
    }
}

void Keeper::unavailable(std::string reason) {
    const std::lock_guard lock{data_->mutex};
    data_->unavailable = std::move(reason);
}

void Keeper::available() {
    unavailable({});
}

std::optional<Refusal> Keeper::keep(const State& state) {
    const std::lock_guard lock{data_->mutex};
    std::optional<Refusal> refused = data_->store.writeAside(state);
    if (!refused) {
        data_->kept = state.game;
    }
    return refused;
}

void Keeper::forget() {
    const std::lock_guard lock{data_->mutex};
    if (!data_->kept.empty()) {
        data_->store.clearAside(std::exchange(data_->kept, {}));
    }
}

Left Keeper::leave(std::chrono::milliseconds limit) {
    std::unique_lock lock{data_->mutex};
    if (!data_->unavailable.empty()) {
        data_->left = data_->unavailable;
    } else if (data_->gameThread.load(std::memory_order_relaxed) == std::this_thread::get_id()) {
        data_->left = data_->takeAndWrite(Data::Clock::now() + limit);
    } else {
        data_->ask(limit);
        data_->answered.wait_for(lock, limit, [this] {
            return data_->left.has_value();
        });
    }
    return data_->endLeave();
}

void Keeper::askLeave(std::chrono::milliseconds limit) {
    const std::lock_guard lock{data_->mutex};
    data_->ask(limit);
}

Left Keeper::endLeave() {
    const std::lock_guard lock{data_->mutex};
    return data_->endLeave();
}

void Keeper::returned() {
    const std::lock_guard lock{data_->mutex};
    if (!data_->game.empty()) {
        data_->store.clear(std::exchange(data_->game, {}));
    }
}

void Keeper::suspend(std::function<void(const std::string& refused)> told) {
    const std::lock_guard lock{data_->mutex};
    data_->told = std::move(told);
    data_->suspendBy = Data::Clock::now() + Data::longestSuspend;
    data_->wanted.store(true, std::memory_order_release);
}

std::optional<Header> Keeper::automaticStart() const {
    for (Header& header : data_->store.states()) {
        if (header.unusable.empty() && !header.tried) {
            return std::move(header);
        }
    }
    return std::nullopt;
}

std::variant<Resume, Refusal> Keeper::resume(const std::string& game) {
    std::variant<Reading, Refusal> read = data_->store.read(game);
    if (auto* refused = std::get_if<Refusal>(&read)) {
        return std::move(*refused);
    }
    data_->store.markTried(game);
    return Resume{std::make_unique<Resume::Data>(Resume::Data{
        data_->store, game, std::make_unique<Reading>(std::move(std::get<Reading>(read)))})};
}

void Keeper::clear(const std::string& game) {
    const std::lock_guard lock{data_->mutex};
    data_->store.clear(game);
    data_->store.clearAside(game);
    if (data_->kept == game) {
        data_->kept.clear();
    }
}

} // namespace game_suspend
