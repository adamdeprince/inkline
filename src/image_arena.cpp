#include "rmt/image_arena.hpp"
#include <QByteArrayView>
#include <algorithm>
#include <cstdlib>
#include <cstring>
#include <cstdio>
#include <limits>
#include <stdexcept>
#include <unistd.h>

namespace rmt {
namespace {
constexpr size_t mib = 1024 * 1024;

size_t configured_mib(const char *name, size_t fallback) {
    const char *value = std::getenv(name);
    if (!value || !*value) return fallback;
    char *end = nullptr;
    const unsigned long long parsed = std::strtoull(value, &end, 10);
    if (!end || *end || parsed > std::numeric_limits<size_t>::max() / mib) return fallback;
    return size_t(parsed) * mib;
}

size_t available_memory() {
#ifdef __linux__
    if (FILE *input = std::fopen("/proc/meminfo", "r")) {
        char line[256]; unsigned long long kib = 0;
        while (std::fgets(line, sizeof(line), input)) {
            if (std::sscanf(line, "MemAvailable: %llu kB", &kib) == 1) {
                std::fclose(input);
                if (kib > std::numeric_limits<size_t>::max() / 1024) return std::numeric_limits<size_t>::max();
                return size_t(kib) * 1024;
            }
        }
        std::fclose(input);
    }
#endif
#if defined(_SC_AVPHYS_PAGES) && defined(_SC_PAGESIZE)
    const long pages = ::sysconf(_SC_AVPHYS_PAGES);
    const long page_size = ::sysconf(_SC_PAGESIZE);
    if (pages > 0 && page_size > 0 && size_t(pages) <= std::numeric_limits<size_t>::max() / size_t(page_size))
        return size_t(pages) * size_t(page_size);
#endif
    return std::numeric_limits<size_t>::max();
}

size_t memory_reserve() { return configured_mib("INKLINE_MEMORY_RESERVE_MIB", 64); }
}

ImageArena::ImageArena(size_t limit_bytes) : fixed_limit_bytes_(limit_bytes) {
    entries_.reserve(256);
}

size_t ImageArena::effective_limit() const {
    if (fixed_limit_bytes_) return fixed_limit_bytes_;
    const size_t available = available_memory();
    if (available == std::numeric_limits<size_t>::max()) return available;
    const size_t reserve = memory_reserve();
    const size_t growth = available > reserve ? available - reserve : 0;
    return storage_.capacity() > std::numeric_limits<size_t>::max() - growth
        ? std::numeric_limits<size_t>::max() : storage_.capacity() + growth;
}

size_t ImageArena::limit_bytes() const { return effective_limit(); }

bool ImageArena::evict_oldest() {
    if (entries_.empty()) return false;
    auto victim = std::min_element(entries_.begin(), entries_.end(), [](const auto &a, const auto &b) {
        return a.second.used < b.second.used;
    });
    live_bytes_ -= victim->second.length;
    entries_.erase(victim);
    return true;
}

bool ImageArena::make_room(size_t bytes) {
    size_t limit = effective_limit();
    if (bytes > limit) return false;
    while (live_bytes_ > limit - bytes && evict_oldest()) {}
    if (live_bytes_ > limit - bytes) return false;
    if (storage_.size() > limit - bytes || storage_.size() > live_bytes_ + live_bytes_ / 2)
        repack();
    return storage_.size() <= limit - bytes;
}

ImageArena::Handle ImageArena::store(const QImage &image) { return store(encode_djvu(image)); }

ImageArena::Handle ImageArena::store(DjvuImage image) {
    if (image.data.isEmpty() || !make_room(size_t(image.data.size()))) return {};
    const size_t offset = storage_.size();
    if (size_t(image.data.size()) > std::numeric_limits<size_t>::max() - offset) return {};
    const size_t required = offset + size_t(image.data.size());
    if (required > storage_.capacity()) storage_.reserve(required);
    storage_.insert(storage_.end(), image.data.begin(), image.data.end());
    uint64_t id = next_id_++;
    if (!id) id = next_id_++;
    entries_.emplace(id, Entry{offset, size_t(image.data.size()), ++clock_});
    live_bytes_ += size_t(image.data.size());
    return {id};
}

QImage ImageArena::load(Handle handle) {
    const auto found = entries_.find(handle.id);
    if (found == entries_.end()) return {};
    found->second.used = ++clock_;
    const auto &entry = found->second;
    return decode_djvu(QByteArrayView(reinterpret_cast<const char *>(storage_.data() + entry.offset), qsizetype(entry.length)));
}

void ImageArena::touch(Handle handle) {
    const auto found = entries_.find(handle.id);
    if (found != entries_.end()) found->second.used = ++clock_;
}
void ImageArena::erase(Handle handle) {
    const auto found = entries_.find(handle.id);
    if (found == entries_.end()) return;
    live_bytes_ -= found->second.length;
    entries_.erase(found);
    if (storage_.size() > live_bytes_ + live_bytes_ / 2) repack();
}
bool ImageArena::contains(Handle handle) const { return entries_.find(handle.id) != entries_.end(); }
size_t ImageArena::bytes(Handle handle) const {
    const auto found = entries_.find(handle.id);
    return found == entries_.end() ? 0 : found->second.length;
}

void ImageArena::set_limit_bytes(size_t limit_bytes) {
    fixed_limit_bytes_ = limit_bytes;
    const size_t limit = effective_limit();
    while (live_bytes_ > limit && evict_oldest()) {}
    repack();
}

void ImageArena::reclaim(bool pressure) {
    const size_t available = available_memory();
    const size_t reserve = memory_reserve();
    size_t release = available < reserve ? reserve - available : 0;
    if (pressure && release == 0 && !entries_.empty()) release = std::max<size_t>(1, live_bytes_ / 4);
    size_t removed = 0;
    while (removed < release && !entries_.empty()) {
        const size_t before = live_bytes_;
        if (!evict_oldest()) break;
        removed += before - live_bytes_;
    }
    if (removed || storage_.size() > live_bytes_ + live_bytes_ / 2) repack();
}

void ImageArena::repack() {
    if (entries_.empty()) { storage_.clear(); storage_.shrink_to_fit(); return; }
    std::vector<std::pair<uint64_t, Entry *>> ordered;
    ordered.reserve(entries_.size());
    for (auto &[id, entry] : entries_) ordered.push_back({id, &entry});
    std::sort(ordered.begin(), ordered.end(), [](const auto &a, const auto &b) { return a.second->offset < b.second->offset; });
    std::vector<unsigned char> packed;
    packed.reserve(live_bytes_);
    for (auto [id, entry] : ordered) {
        (void)id;
        const size_t next = packed.size();
        packed.insert(packed.end(), storage_.begin() + std::ptrdiff_t(entry->offset),
                      storage_.begin() + std::ptrdiff_t(entry->offset + entry->length));
        entry->offset = next;
    }
    storage_.swap(packed);
}

ImageArena &shared_image_arena() {
    static ImageArena arena([] {
        const char *value = std::getenv("INKLINE_IMAGE_ARENA_MIB");
        if (!value || !*value || std::strcmp(value, "auto") == 0) return size_t(0);
        char *end = nullptr;
        const unsigned long long parsed = std::strtoull(value, &end, 10);
        if (!end || *end || !parsed || parsed > std::numeric_limits<size_t>::max() / mib) return size_t(0);
        return size_t(parsed) * mib;
    }());
    return arena;
}
}
