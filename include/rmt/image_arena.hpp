#ifndef RMT_IMAGE_ARENA_HPP
#define RMT_IMAGE_ARENA_HPP
#include "rmt/djvu_image.hpp"
#include <cstddef>
#include <cstdint>
#include <unordered_map>
#include <vector>

namespace rmt {
class ImageArena {
public:
    struct Handle {
        uint64_t id = 0;
        explicit operator bool() const { return id != 0; }
        bool operator==(const Handle &other) const { return id == other.id; }
    };

    explicit ImageArena(size_t limit_bytes);
    Handle store(const QImage &image);
    Handle store(DjvuImage image);
    QImage load(Handle handle);
    void touch(Handle handle);
    void erase(Handle handle);
    bool contains(Handle handle) const;
    size_t bytes(Handle handle) const;
    size_t live_bytes() const { return live_bytes_; }
    size_t allocated_bytes() const { return storage_.capacity(); }
    size_t limit_bytes() const;
    size_t objects() const { return entries_.size(); }
    // Zero selects an adaptive budget based on currently available RAM.
    void set_limit_bytes(size_t limit_bytes);
    void reclaim(bool pressure);
    void repack();

private:
    struct Entry { size_t offset = 0, length = 0; uint64_t used = 0; };
    size_t fixed_limit_bytes_, live_bytes_ = 0;
    uint64_t next_id_ = 1, clock_ = 0;
    std::vector<unsigned char> storage_;
    std::unordered_map<uint64_t, Entry> entries_;
    bool make_room(size_t bytes);
    size_t effective_limit() const;
    bool evict_oldest();
};

ImageArena &shared_image_arena();
}
#endif
