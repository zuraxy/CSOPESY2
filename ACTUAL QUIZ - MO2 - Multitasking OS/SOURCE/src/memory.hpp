#pragma once

#include <cstddef>
#include <cstdint>
#include <filesystem>
#include <fstream>
#include <map>
#include <optional>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

namespace csopesy {

using ProcessId = std::size_t;

// Paged-out pages, kept in a readable text file. Each page occupies one line (a "slot")
// padded to a power-of-two length, so slots can be rewritten in place and reused.
class BackingStore {
public:
    explicit BackingStore(const std::filesystem::path& file);

    void save(ProcessId id, const std::string& name, std::size_t page,
              const std::uint8_t* data, std::size_t size);
    // Reads a page back and frees its slot. Returns false if the page was never paged out.
    bool load(ProcessId id, std::size_t page, std::uint8_t* data, std::size_t size);
    void release(ProcessId id);
    void flush();

private:
    struct Slot {
        std::size_t offset;
        std::size_t length;
    };
    using Key = std::pair<ProcessId, std::size_t>;

    Slot reserve(std::size_t needed);
    void discard(const Slot& slot);
    void writeAt(std::size_t offset, const std::string& text);

    std::fstream file_;
    std::size_t end_ = 0;
    bool dirty_ = false;
    std::map<Key, Slot> used_;
    std::map<std::size_t, std::vector<std::size_t>> free_;
};

struct MemoryStats {
    std::size_t totalBytes;
    std::size_t frameBytes;
    std::size_t totalFrames;
    std::size_t usedFrames;
    std::uint64_t pagedIn;
    std::uint64_t pagedOut;
};

// Demand paging allocator over a pre-allocated block of emulated physical memory.
// A frame touched during the current tick is pinned: no other CPU may evict it until
// the next tick. Replacement picks the least recently used unpinned frame.
class MemoryManager {
public:
    MemoryManager(std::size_t totalBytes, std::size_t frameBytes,
                  const std::filesystem::path& backingStore);

    void add(ProcessId id, std::string name, std::size_t bytes);
    // Frees every frame and backing store slot owned by the process.
    void remove(ProcessId id);

    void beginTick();
    void pinIfResident(ProcessId id, std::size_t page);
    // Makes the page resident and pins it, handling the page fault if needed.
    // Returns false when every frame is pinned by another CPU.
    bool require(ProcessId id, std::size_t page);

    // The addressed page must be resident (call require first).
    std::uint8_t read(ProcessId id, std::size_t address) const;
    void write(ProcessId id, std::size_t address, std::uint8_t value);

    std::size_t frameBytes() const { return frameBytes_; }
    std::size_t totalBytes() const { return bytes_.size(); }
    std::size_t residentBytes(ProcessId id) const;
    MemoryStats stats() const;
    void flush() { store_.flush(); }

private:
    struct Frame {
        std::optional<ProcessId> owner;
        std::size_t page = 0;
        std::uint64_t pinnedAt = 0;
        std::uint64_t lastUsed = 0;
    };
    struct Space {
        std::string name;
        std::vector<std::optional<std::size_t>> pages;
        std::size_t resident = 0;
    };

    void touch(std::size_t frame);
    std::optional<std::size_t> chooseFrame() const;
    std::uint8_t* frameData(std::size_t frame) { return bytes_.data() + frame * frameBytes_; }
    std::size_t physical(ProcessId id, std::size_t address) const;

    std::size_t frameBytes_;
    std::vector<std::uint8_t> bytes_;
    std::vector<Frame> frames_;
    std::unordered_map<ProcessId, Space> spaces_;
    BackingStore store_;
    std::uint64_t tick_ = 1;
    std::uint64_t uses_ = 0;
    std::uint64_t pagedIn_ = 0;
    std::uint64_t pagedOut_ = 0;
};

} // namespace csopesy
