#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <memory>
#include <string>
#include <string_view>

namespace slate {

// Offsets and lengths are bytes. Opening a file reads only its metadata.
class Document {
public:
    Document();
    ~Document();
    Document(Document&&) noexcept;
    Document& operator=(Document&&) noexcept;
    Document(const Document&) = delete;
    Document& operator=(const Document&) = delete;

    void open(const std::filesystem::path& path);
    // The caller retains its descriptor. Used for files opened by a mobile document provider.
    void open_descriptor(int descriptor, const std::filesystem::path& display_name);
    std::uint64_t size() const;
    std::string read(std::uint64_t offset, std::size_t count) const;
    std::size_t read_into(std::uint64_t offset, char* destination, std::size_t capacity) const;
    void replace(std::uint64_t offset, std::uint64_t erase_length, std::string_view inserted);
    bool dirty() const;
    std::filesystem::path path() const;

    // Independent model sharing immutable text. A worker can save its own snapshot.
    Document snapshot() const;
    // Constant-time identity check on the piece tree and its backing file.
    bool shares_content(const Document& snapshot) const;
    // Update the tracked path after an in-place filesystem rename of the same inode.
    void relocate(const std::filesystem::path& path);
    // Rebind the backing provider descriptor after a rename (e.g. Android FUSE) while keeping edits intact.
    void rebind_descriptor(int descriptor, const std::filesystem::path& display_name);
    void save(const std::filesystem::path& path);

private:
    struct State;
    explicit Document(std::unique_ptr<State>);
    std::unique_ptr<State> state_;
};

} // namespace slate
