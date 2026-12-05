#include "memory.hpp"

#include <algorithm>
#include <cstdio>
#include <sstream>
#include <stdexcept>

namespace csopesy {
namespace {

constexpr std::size_t minimumSlot = 64;
const std::string dataMarker = " data:";

} // namespace

BackingStore::BackingStore(const std::filesystem::path& file)
    : file_(file, std::ios::in | std::ios::out | std::ios::trunc | std::ios::binary) {
    if (!file_) {
        throw std::runtime_error("Could not open " + file.string() + ".");
    }
    const std::string header =
        "CSOPESY backing store. [USED] = page currently swapped out, [FREE] = reusable slot.\n"
        "Data is listed as address=value for every non-zero 16-bit word of the page (hex).\n";
    writeAt(0, header);
    end_ = header.size();
    flush();
}

void BackingStore::writeAt(std::size_t offset, const std::string& text) {
    file_.clear();
    file_.seekp(static_cast<std::streamoff>(offset));
    file_.write(text.data(), static_cast<std::streamsize>(text.size()));
    dirty_ = true;
}

BackingStore::Slot BackingStore::reserve(std::size_t needed) {
    std::size_t length = minimumSlot;
    while (length < needed) {
        length *= 2;
    }
    auto& available = free_[length];
    if (!available.empty()) {
        const Slot slot{available.back(), length};
        available.pop_back();
        return slot;
    }
    const Slot slot{end_, length};
    end_ += length;
    return slot;
}

void BackingStore::discard(const Slot& slot) {
    writeAt(slot.offset, "[FREE]");
    free_[slot.length].push_back(slot.offset);
}

void BackingStore::save(ProcessId id, const std::string& name, std::size_t page,
                        const std::uint8_t* data, std::size_t size) {
    std::string record = "[USED] process=" + name + " pid=" + std::to_string(id + 1)
        + " page=" + std::to_string(page) + dataMarker;
    for (std::size_t i = 0; i + 1 < size; i += 2) {
        const unsigned word = data[i] | (data[i + 1] << 8);
        if (word != 0) {
            char text[40];
            std::snprintf(text, sizeof text, " 0x%04zX=%04X", page * size + i, word);
            record += text;
        }
    }
    const Key key{id, page};
    if (const auto old = used_.find(key); old != used_.end()) {
        discard(old->second);
        used_.erase(old);
    }
    const Slot slot = reserve(record.size() + 1);
    record.resize(slot.length - 1, ' ');
    record += '\n';
    writeAt(slot.offset, record);
    used_.emplace(key, slot);
}

bool BackingStore::load(ProcessId id, std::size_t page, std::uint8_t* data, std::size_t size) {
    const auto entry = used_.find({id, page});
    if (entry == used_.end()) {
        return false;
    }
    std::string record(entry->second.length, '\0');
    file_.clear();
    file_.seekg(static_cast<std::streamoff>(entry->second.offset));
    file_.read(record.data(), static_cast<std::streamsize>(record.size()));
    const auto marker = record.find(dataMarker);
    if (!file_ || marker == std::string::npos) {
        throw std::runtime_error("Could not read a page from the backing store.");
    }
    std::fill(data, data + size, std::uint8_t{0});
    std::istringstream words(record.substr(marker + dataMarker.size()));
    std::string word;
    while (words >> word) {
        const auto equals = word.find('=');
        const std::size_t offset = std::stoull(word.substr(0, equals), nullptr, 16) - page * size;
        const auto value = std::stoul(word.substr(equals + 1), nullptr, 16);
        data[offset] = static_cast<std::uint8_t>(value & 0xFF);
        data[offset + 1] = static_cast<std::uint8_t>(value >> 8);
    }
    discard(entry->second);
    used_.erase(entry);
    return true;
}

void BackingStore::release(ProcessId id) {
    auto entry = used_.lower_bound({id, 0});
    while (entry != used_.end() && entry->first.first == id) {
        discard(entry->second);
        entry = used_.erase(entry);
    }
}

void BackingStore::flush() {
    if (dirty_) {
        file_.flush();
        dirty_ = false;
    }
}

MemoryManager::MemoryManager(std::size_t totalBytes, std::size_t frameBytes,
                             const std::filesystem::path& backingStore)
    : frameBytes_(frameBytes),
      bytes_(totalBytes / frameBytes * frameBytes),
      frames_(totalBytes / frameBytes),
      store_(backingStore) {
    if (frames_.empty()) {
        throw std::invalid_argument("Memory must hold at least one frame.");
    }
}

void MemoryManager::add(ProcessId id, std::string name, std::size_t bytes) {
    const std::size_t pages = (bytes + frameBytes_ - 1) / frameBytes_;
    spaces_.emplace(id, Space{std::move(name),
                              std::vector<std::optional<std::size_t>>(pages), 0});
}

void MemoryManager::remove(ProcessId id) {
    const auto space = spaces_.find(id);
    if (space == spaces_.end()) {
        return;
    }
    for (const auto& frame : space->second.pages) {
        if (frame) {
            frames_[*frame] = {};
        }
    }
    store_.release(id);
    spaces_.erase(space);
}

void MemoryManager::beginTick() {
    ++tick_;
}

void MemoryManager::touch(std::size_t frame) {
    frames_[frame].pinnedAt = tick_;
    frames_[frame].lastUsed = ++uses_;
}

void MemoryManager::pinIfResident(ProcessId id, std::size_t page) {
    if (const auto frame = spaces_.at(id).pages.at(page)) {
        touch(*frame);
    }
}

std::optional<std::size_t> MemoryManager::chooseFrame() const {
    std::optional<std::size_t> victim;
    for (std::size_t i = 0; i < frames_.size(); ++i) {
        const Frame& frame = frames_[i];
        if (!frame.owner) {
            return i;
        }
        if (frame.pinnedAt != tick_ && (!victim || frame.lastUsed < frames_[*victim].lastUsed)) {
            victim = i;
        }
    }
    return victim;
}

bool MemoryManager::require(ProcessId id, std::size_t page) {
    Space& space = spaces_.at(id);
    if (const auto frame = space.pages.at(page)) {
        touch(*frame);
        return true;
    }
    const auto chosen = chooseFrame();
    if (!chosen) {
        return false;
    }
    Frame& frame = frames_[*chosen];
    if (frame.owner) {
        Space& victim = spaces_.at(*frame.owner);
        store_.save(*frame.owner, victim.name, frame.page, frameData(*chosen), frameBytes_);
        victim.pages[frame.page].reset();
        --victim.resident;
        ++pagedOut_;
    }
    if (!store_.load(id, page, frameData(*chosen), frameBytes_)) {
        std::fill_n(frameData(*chosen), frameBytes_, std::uint8_t{0});
    }
    frame.owner = id;
    frame.page = page;
    space.pages[page] = *chosen;
    ++space.resident;
    ++pagedIn_;
    touch(*chosen);
    return true;
}

std::size_t MemoryManager::physical(ProcessId id, std::size_t address) const {
    const auto frame = spaces_.at(id).pages.at(address / frameBytes_);
    if (!frame) {
        throw std::logic_error("Accessed a page that is not resident.");
    }
    return *frame * frameBytes_ + address % frameBytes_;
}

std::uint8_t MemoryManager::read(ProcessId id, std::size_t address) const {
    return bytes_[physical(id, address)];
}

void MemoryManager::write(ProcessId id, std::size_t address, std::uint8_t value) {
    bytes_[physical(id, address)] = value;
}

std::size_t MemoryManager::residentBytes(ProcessId id) const {
    const auto space = spaces_.find(id);
    return space == spaces_.end() ? 0 : space->second.resident * frameBytes_;
}

MemoryStats MemoryManager::stats() const {
    const auto used = static_cast<std::size_t>(std::count_if(
        frames_.begin(), frames_.end(), [](const Frame& frame) { return frame.owner.has_value(); }));
    return {bytes_.size(), frameBytes_, frames_.size(), used, pagedIn_, pagedOut_};
}

} // namespace csopesy
