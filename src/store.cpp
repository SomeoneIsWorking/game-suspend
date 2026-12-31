#include "game_suspend/store.hpp"

#include <zstd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <stdexcept>
#include <system_error>
#include <utility>

#ifdef _WIN32
#include <io.h>
#else
#include <unistd.h>
#endif

// A file: `mark`, the header, then each part as its name, version, packing and chunks, a chunk
// being its length and that many bytes, one of length 0 ending the part. An empty name ends the
// parts, the checksum of everything before it the file. Numbers are little-endian.

namespace game_suspend {
namespace {

namespace fs = std::filesystem;

constexpr std::array<char, 8> mark{'G', 'S', 'U', 'S', 'P', 'N', 'D', '1'};
constexpr const char* stateEnding = ".suspended";
constexpr const char* asideEnding = ".earlier";
constexpr const char* triedEnding = ".tried";
/// Added to the name of a file that is being written.
constexpr const char* freshEnding = ".new";
constexpr std::size_t longestText = 1U << 20U;
constexpr std::size_t chunkSize = 1U << 18U;
constexpr int level = 1;

/// The file is not whole, or not one of these.
class Damaged : public std::runtime_error {
  public:
    Damaged() : std::runtime_error{"The suspended game is damaged."} {
    }
};

class Checksum {
  public:
    void add(std::span<const std::byte> bytes) {
        for (const std::byte byte : bytes) {
            value_ = (value_ ^ std::to_integer<std::uint64_t>(byte)) * 1099511628211ULL;
        }
    }
    [[nodiscard]] std::uint64_t value() const {
        return value_;
    }

  private:
    std::uint64_t value_{14695981039346656037ULL};
};

std::FILE* openFile(const fs::path& file, bool writes) {
#ifdef _WIN32
    return _wfopen(file.c_str(), writes ? L"wb" : L"rb");
#else
    return std::fopen(file.c_str(), writes ? "wb" : "rb");
#endif
}

struct Close {
    void operator()(std::FILE* file) const {
        std::fclose(file);
    }
};
using File = std::unique_ptr<std::FILE, Close>;

class Writer {
  public:
    explicit Writer(const fs::path& file) : file_{openFile(file, true)} {
        if (!file_) {
            fail();
        }
    }
    void bytes(std::span<const std::byte> bytes) {
        if (std::fwrite(bytes.data(), 1, bytes.size(), file_.get()) != bytes.size()) {
            fail();
        }
        checksum_.add(bytes);
    }
    template <typename Number> void number(Number value) {
        std::array<std::byte, sizeof(Number)> out{};
        for (std::size_t i = 0; i < out.size(); ++i) {
            out.at(i) = static_cast<std::byte>(static_cast<std::uint64_t>(value) >> (8 * i));
        }
        bytes(out);
    }
    void text(const std::string& text) {
        number(static_cast<std::uint32_t>(text.size()));
        bytes(std::as_bytes(std::span{text}));
    }
    /// The checksum, and all of it on the disk.
    void finish() {
        number(checksum_.value());
        if (std::fflush(file_.get()) != 0) {
            fail();
        }
#ifdef _WIN32
        if (_commit(_fileno(file_.get())) != 0) {
#else
        if (::fsync(::fileno(file_.get())) != 0) {
#endif
            fail();
        }
    }

  private:
    [[noreturn]] static void fail() {
        throw std::system_error{errno, std::generic_category()};
    }
    File file_;
    Checksum checksum_;
};

class Reader {
  public:
    explicit Reader(const fs::path& file) : file_{openFile(file, false)} {
        if (!file_) {
            throw Damaged{};
        }
    }
    void bytes(std::span<std::byte> into) {
        if (std::fread(into.data(), 1, into.size(), file_.get()) != into.size()) {
            throw Damaged{};
        }
        checksum_.add(into);
    }
    template <typename Number> Number number() {
        std::array<std::byte, sizeof(Number)> in{};
        bytes(in);
        std::uint64_t value = 0;
        for (std::size_t i = 0; i < in.size(); ++i) {
            value |= std::to_integer<std::uint64_t>(in.at(i)) << (8 * i);
        }
        return static_cast<Number>(value);
    }
    std::string text() {
        const auto size = number<std::uint32_t>();
        if (size > longestText) {
            throw Damaged{};
        }
        std::string text(size, '\0');
        bytes(std::as_writable_bytes(std::span{text}));
        return text;
    }
    [[nodiscard]] std::uint64_t checksum() const {
        return checksum_.value();
    }
    [[nodiscard]] std::fpos_t at() {
        std::fpos_t at{};
        if (std::fgetpos(file_.get(), &at) != 0) {
            throw Damaged{};
        }
        return at;
    }
    void go(const std::fpos_t& at) {
        if (std::fsetpos(file_.get(), &at) != 0) {
            throw Damaged{};
        }
    }

  private:
    File file_;
    Checksum checksum_;
};

void writeChunk(Writer& writer, std::span<const std::byte> bytes) {
    if (!bytes.empty()) {
        writer.number(static_cast<std::uint32_t>(bytes.size()));
        writer.bytes(bytes);
    }
}

class StoredOutput : public Output {
  public:
    explicit StoredOutput(Writer& writer) : writer_{&writer} {
    }
    void put(std::span<const std::byte> bytes) override {
        while (!bytes.empty()) {
            const std::size_t size = std::min(bytes.size(), chunkSize);
            writeChunk(*writer_, bytes.first(size));
            bytes = bytes.subspan(size);
        }
    }

  private:
    Writer* writer_;
};

struct FreeCompressor {
    void operator()(ZSTD_CStream* stream) const {
        ZSTD_freeCStream(stream);
    }
};
struct FreeDecompressor {
    void operator()(ZSTD_DStream* stream) const {
        ZSTD_freeDStream(stream);
    }
};

class CompressedOutput : public Output {
  public:
    explicit CompressedOutput(Writer& writer)
        : writer_{&writer}, stream_{ZSTD_createCStream()}, packed_(chunkSize) {
        ZSTD_CCtx_setParameter(stream_.get(), ZSTD_c_compressionLevel, level);
    }
    void put(std::span<const std::byte> bytes) override {
        run(bytes, ZSTD_e_continue);
    }
    void finish() {
        run({}, ZSTD_e_end);
    }

  private:
    void run(std::span<const std::byte> bytes, ZSTD_EndDirective how) {
        ZSTD_inBuffer in{bytes.data(), bytes.size(), 0};
        for (bool more = true; more;) {
            ZSTD_outBuffer out{packed_.data(), packed_.size(), 0};
            const std::size_t left = ZSTD_compressStream2(stream_.get(), &out, &in, how);
            if (ZSTD_isError(left) != 0) {
                throw std::runtime_error{ZSTD_getErrorName(left)};
            }
            writeChunk(*writer_, std::span{packed_}.first(out.pos));
            more = how == ZSTD_e_end ? left != 0 : in.pos < in.size;
        }
    }
    Writer* writer_;
    std::unique_ptr<ZSTD_CStream, FreeCompressor> stream_;
    std::vector<std::byte> packed_;
};

void writePart(Writer& writer, const Part& part) {
    if (part.name.empty()) {
        throw std::invalid_argument{"a part has no name"};
    }
    writer.text(part.name);
    writer.number(part.version);
    writer.number(static_cast<std::uint8_t>(part.packing));
    if (part.packing == Packing::Stored) {
        StoredOutput out{writer};
        part.write(out);
    } else {
        CompressedOutput out{writer};
        part.write(out);
        out.finish();
    }
    writer.number(std::uint32_t{0});
}

/// `game` as a file name: letters, digits, `-` and `_` as they are, the rest as `%` and its number.
std::string nameOf(const std::string& game) {
    std::string name;
    for (const char letter : game) {
        const auto code = static_cast<unsigned char>(letter);
        const bool plain = (code >= '0' && code <= '9') || (code >= 'a' && code <= 'z') ||
                           (code >= 'A' && code <= 'Z') || code == '-' || code == '_';
        if (plain) {
            name += letter;
        } else {
            constexpr const char* digits = "0123456789abcdef";
            name += '%';
            name += digits[code >> 4U];
            name += digits[code & 15U];
        }
    }
    return name;
}

/// The game whose state lies in a file `name`, or nothing when `nameOf` never made it.
std::optional<std::string> gameOf(const std::string& name) {
    std::string game;
    for (std::size_t at = 0; at < name.size(); ++at) {
        if (name[at] != '%') {
            game += name[at];
            continue;
        }
        unsigned code = 0;
        const char* digits = name.data() + at + 1;
        if (at + 2 >= name.size() ||
            std::from_chars(digits, digits + 2, code, 16).ptr != digits + 2) {
            return std::nullopt;
        }
        game += static_cast<char>(code);
        at += 2;
    }
    return game;
}

Header readHeader(Reader& reader, const Check& check) {
    std::array<char, mark.size()> found{};
    reader.bytes(std::as_writable_bytes(std::span{found}));
    if (found != mark) {
        throw Damaged{};
    }
    Header header;
    header.writer = reader.text();
    header.game = reader.text();
    header.written = std::chrono::system_clock::time_point{
        std::chrono::duration_cast<std::chrono::system_clock::duration>(
            std::chrono::milliseconds{reader.number<std::int64_t>()})};
    const auto facts = reader.number<std::uint32_t>();
    for (std::uint32_t i = 0; i < facts; ++i) {
        std::string name = reader.text();
        header.facts[std::move(name)] = reader.text();
    }
    header.unusable = check(header);
    return header;
}

std::string wordsOf(const std::system_error& error) {
    return "The game could not be written to the disk: " + error.code().message() + ".";
}

} // namespace

Part blockPart(std::string name, std::uint32_t version, std::vector<std::byte> bytes,
               Packing packing) {
    return {.name = std::move(name),
            .version = version,
            .packing = packing,
            .write = [bytes = std::move(bytes)](Output& out) {
                out.put(bytes);
            }};
}

struct Reading::Data {
    struct Found {
        std::uint32_t version;
        Packing packing;
        std::fpos_t at;
    };
    explicit Data(const fs::path& file) : reader{file} {
    }

    /// The next bytes of the open part as they lie in the file; none at its end.
    std::size_t raw(std::span<std::byte> into) {
        if (inChunk == 0 && !ended) {
            inChunk = reader.number<std::uint32_t>();
            ended = inChunk == 0;
        }
        const std::size_t size = std::min<std::size_t>(into.size(), inChunk);
        reader.bytes(into.first(size));
        inChunk -= static_cast<std::uint32_t>(size);
        return size;
    }

    Reader reader;
    Header header;
    std::map<std::string, Found> parts;
    Packing packing{Packing::Stored};
    std::uint32_t inChunk{0};
    bool ended{true};
    std::unique_ptr<ZSTD_DStream, FreeDecompressor> stream;
    std::vector<std::byte> packed;
    ZSTD_inBuffer in{nullptr, 0, 0};
};

Reading::Reading(std::unique_ptr<Data> data) : data_{std::move(data)} {
}
Reading::Reading(Reading&&) noexcept = default;
Reading& Reading::operator=(Reading&&) noexcept = default;
Reading::~Reading() = default;

const Header& Reading::header() const {
    return data_->header;
}

std::optional<std::uint32_t> Reading::version(const std::string& name) const {
    const auto found = data_->parts.find(name);
    return found == data_->parts.end() ? std::nullopt : std::optional{found->second.version};
}

bool Reading::open(const std::string& name) {
    const auto found = data_->parts.find(name);
    if (found == data_->parts.end()) {
        return false;
    }
    data_->reader.go(found->second.at);
    data_->packing = found->second.packing;
    data_->inChunk = 0;
    data_->ended = false;
    data_->in = {nullptr, 0, 0};
    data_->stream.reset(ZSTD_createDStream());
    data_->packed.resize(chunkSize);
    return true;
}

std::size_t Reading::get(std::span<std::byte> into) {
    std::size_t given = 0;
    while (given < into.size()) {
        const std::span<std::byte> left = into.subspan(given);
        if (data_->packing == Packing::Stored) {
            const std::size_t size = data_->raw(left);
            if (size == 0) {
                break;
            }
            given += size;
            continue;
        }
        ZSTD_outBuffer out{left.data(), left.size(), 0};
        const std::size_t before = data_->in.pos;
        const std::size_t wants = ZSTD_decompressStream(data_->stream.get(), &out, &data_->in);
        if (ZSTD_isError(wants) != 0) {
            throw Damaged{};
        }
        given += out.pos;
        if (out.pos == 0 && data_->in.pos == before) {
            const std::size_t size = data_->raw(data_->packed);
            if (size == 0) {
                break;
            }
            data_->in = {data_->packed.data(), size, 0};
        }
    }
    return given;
}

std::vector<std::byte> Reading::rest() {
    std::vector<std::byte> all;
    for (std::size_t size = 0;;) {
        all.resize(size + chunkSize);
        const std::size_t got = get(std::span{all}.subspan(size));
        size += got;
        if (got < chunkSize) {
            all.resize(size);
            return all;
        }
    }
}

Check sameWriter(std::string writer) {
    return [writer = std::move(writer)](const Header& header) {
        return header.writer == writer ? std::string{} : "It was suspended by another version.";
    };
}

Store::Store(fs::path folder, Check check) : folder_{std::move(folder)}, check_{std::move(check)} {
}

fs::path Store::fileOf(const std::string& game, const char* ending) const {
    return folder_ / (nameOf(game) + ending);
}

std::vector<Header> Store::states() const {
    std::vector<Header> all;
    std::error_code none;
    for (const fs::directory_entry& entry : fs::directory_iterator{folder_, none}) {
        if (entry.path().extension() != stateEnding) {
            continue;
        }
        try {
            Reader reader{entry.path()};
            Header header = readHeader(reader, check_);
            header.tried = fs::exists(fileOf(header.game, triedEnding), none);
            all.push_back(std::move(header));
        } catch (const Damaged& damaged) {
            // Told of as well, or its owner could never clear it.
            if (const auto game = gameOf(entry.path().stem().string())) {
                Header header;
                header.game = *game;
                header.unusable = damaged.what();
                all.push_back(std::move(header));
            }
        }
    }
    std::ranges::sort(all, std::ranges::greater{}, &Header::written);
    return all;
}

std::optional<Header> Store::find(const std::string& game) const {
    for (Header& header : states()) {
        if (header.game == game) {
            return std::move(header);
        }
    }
    return std::nullopt;
}

std::variant<Reading, Refusal> Store::read(const std::string& game) const {
    const fs::path file = fileOf(game, stateEnding);
    std::error_code none;
    if (!fs::exists(file, none)) {
        return Refusal{"There is no suspended game."};
    }
    try {
        auto data = std::make_unique<Reading::Data>(file);
        data->header = readHeader(data->reader, check_);
        if (!data->header.unusable.empty()) {
            return Refusal{data->header.unusable};
        }
        std::vector<std::byte> bytes(chunkSize);
        for (std::string name = data->reader.text(); !name.empty(); name = data->reader.text()) {
            const auto version = data->reader.number<std::uint32_t>();
            const auto packing = static_cast<Packing>(data->reader.number<std::uint8_t>());
            data->parts.insert_or_assign(name,
                                         Reading::Data::Found{version, packing, data->reader.at()});
            data->ended = false;
            while (data->raw(bytes) != 0) {
            }
        }
        const std::uint64_t checksum = data->reader.checksum();
        if (data->reader.number<std::uint64_t>() != checksum) {
            return Refusal{Damaged{}.what()};
        }
        return Reading{std::move(data)};
    } catch (const Damaged& damaged) {
        return Refusal{damaged.what()};
    }
}

std::optional<Refusal> Store::writeTo(const fs::path& file, const State& state) const {
    fs::path fresh = file;
    fresh += freshEnding;
    std::error_code none;
    try {
        fs::create_directories(folder_);
        {
            Writer writer{fresh};
            writer.bytes(std::as_bytes(std::span{mark}));
            writer.text(state.writer);
            writer.text(state.game);
            writer.number(std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::system_clock::now().time_since_epoch())
                              .count());
            writer.number(static_cast<std::uint32_t>(state.facts.size()));
            for (const auto& [name, value] : state.facts) {
                writer.text(name);
                writer.text(value);
            }
            for (const Part& part : state.parts) {
                writePart(writer, part);
            }
            writer.text({});
            writer.finish();
        }
        fs::rename(fresh, file);
        return std::nullopt;
    } catch (const std::system_error& error) {
        fs::remove(fresh, none);
        return Refusal{wordsOf(error)};
    } catch (const std::exception& error) {
        fs::remove(fresh, none);
        return Refusal{error.what()};
    }
}

std::optional<Refusal> Store::write(const State& state) const {
    std::optional<Refusal> refused = writeTo(fileOf(state.game, stateEnding), state);
    if (!refused) {
        unmarkTried(state.game);
    }
    return refused;
}

void Store::clear(const std::string& game) const {
    std::error_code none;
    const fs::path file = fileOf(game, stateEnding);
    fs::remove(file, none);
    // What a process that was ended while it wrote left behind.
    fs::remove(fs::path{file} += freshEnding, none);
    unmarkTried(game);
}

std::optional<Refusal> Store::writeAside(const State& state) const {
    return writeTo(fileOf(state.game, asideEnding), state);
}

bool Store::useAside(const std::string& game) const {
    std::error_code failed;
    fs::rename(fileOf(game, asideEnding), fileOf(game, stateEnding), failed);
    if (!failed) {
        unmarkTried(game);
    }
    return !failed;
}

void Store::clearAside(const std::string& game) const {
    std::error_code none;
    fs::remove(fileOf(game, asideEnding), none);
}

void Store::markTried(const std::string& game) const {
    std::ofstream{fileOf(game, triedEnding)}.flush();
}

void Store::unmarkTried(const std::string& game) const {
    std::error_code none;
    fs::remove(fileOf(game, triedEnding), none);
}

} // namespace game_suspend
