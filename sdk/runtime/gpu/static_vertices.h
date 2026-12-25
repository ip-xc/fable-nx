// Vertices that do not change, kept on the render thread's side so that the title thread need not copy them for every
// draw (GRAPHICSMODS.md, "Static vertices").
//
// The render thread sees every copied span. One whose bytes stayed the same for a while goes to a store and is published
// in a table. The title thread then records "span n of the store" instead of the bytes, after comparing two samples of the
// guest memory with the published ones. The render thread compares all bytes of a published span every few frames and
// takes it back when they differ: from then on it is copied again.
#pragma once

#include <array>
#include <atomic>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>

namespace gpu {

// the store, for a backend that keeps GPU copies: bytes at an address in it never change within an epoch
struct StaticStore {
    const uint8_t* begin = nullptr;
    const uint8_t* end = nullptr;
    uint32_t epoch = 0;
};
inline StaticStore g_static_store;  // the render thread's

class StaticVertices {
public:
    static constexpr uint32_t kMinBytes = 512;  // less is copied as fast as it is checked

    ~StaticVertices() { std::free(store_); }

    // title thread: the span's place in the store, false when it has to be copied. now: the span in guest memory
    bool Find(uint32_t from, uint32_t bytes, const uint8_t* now, uint32_t& off, uint32_t& epoch) const {
        const Shared& s = shared_[Slot(from, bytes)];
        const uint32_t seq = s.seq.load(std::memory_order_acquire);
        if ((seq & 1) || s.key.load(std::memory_order_relaxed) != Key(from, bytes)) return false;
        const uint64_t mid = s.mid.load(std::memory_order_relaxed), last = s.last.load(std::memory_order_relaxed);
        off = s.off.load(std::memory_order_relaxed);
        epoch = s.epoch.load(std::memory_order_relaxed);
        std::atomic_thread_fence(std::memory_order_acquire);
        if (s.seq.load(std::memory_order_relaxed) != seq) return false;
        return Word(now + Middle(bytes)) == mid && Word(now + bytes - 8) == last;
    }

    // render thread, once a frame
    void NextFrame() { frame_++; }

    // render thread: the bytes of a span the title found; guest: the span in guest memory
    const uint8_t* Use(uint32_t from, uint32_t bytes, uint32_t off, uint32_t epoch, const uint8_t* guest) {
        if (epoch != g_static_store.epoch) return guest;  // the store started over since
        const uint32_t slot = Slot(from, bytes);
        Entry& e = entries_[slot];
        if (e.key == Key(from, bytes) && e.off == off && e.published) {
            e.seen = frame_;
            if (((frame_ + slot) & kCheckMask) == 0 && e.checked != frame_) {
                e.checked = frame_;
                if (std::memcmp(store_ + off, guest, bytes)) {
                    e.published = false;
                    e.same = 0;
                    if (e.strikes < 5) e.strikes++;
                    Publish(slot, 0, 0, nullptr, 0);
                }
            }
        }
        return store_ + off;
    }

    // render thread: a span the title copied
    void Learn(uint32_t from, uint32_t bytes, const uint8_t* copy) {
        if (bytes < kMinBytes || bytes > kStoreBytes / 16) return;
        const uint32_t slot = Slot(from, bytes);
        Entry& e = entries_[slot];
        if (e.key != Key(from, bytes)) {
            if (e.key && frame_ - e.seen < kForgetFrames) return;  // the slot's span is still being drawn
            if (e.published) Publish(slot, 0, 0, nullptr, 0);
            e = {};
            e.key = Key(from, bytes);
        } else if (e.seen == frame_) {
            return;
        }
        e.seen = frame_;
        const uint64_t samples = Samples(copy, bytes);
        if (samples != e.samples) {
            e.samples = samples;
            e.same = 0;
            return;
        }
        if (e.published || ++e.same < (kSameFrames << e.strikes)) return;
        const uint32_t at = (used_ + 63) & ~63u;
        if (!store_ || at + bytes > kStoreBytes) {
            StartOver();
            return;
        }
        std::memcpy(store_ + at, copy, bytes);
        used_ = at + bytes;
        e.off = at;
        e.published = true;
        Publish(slot, e.key, at, copy, bytes);
    }

private:
    static constexpr uint32_t kSlots = 1u << 14, kStoreBytes = 48u << 20;
    static constexpr uint32_t kSameFrames = 30, kForgetFrames = 120, kCheckMask = 3;

    struct Shared {
        std::atomic<uint32_t> seq{0}, off{0}, epoch{0};
        std::atomic<uint64_t> key{0}, mid{0}, last{0};
    };
    struct Entry {
        uint64_t key = 0, samples = 0;
        uint32_t seen = 0, checked = 0, same = 0, off = 0;
        uint8_t strikes = 0;
        bool published = false;
    };

    static uint64_t Key(uint32_t from, uint32_t bytes) { return uint64_t(from) << 32 | bytes; }
    static uint32_t Slot(uint32_t from, uint32_t bytes) {
        return uint32_t((Key(from, bytes) * 0x9E3779B97F4A7C15ull) >> 50);
    }
    static uint32_t Middle(uint32_t bytes) { return bytes / 2 & ~7u; }
    static uint64_t Word(const uint8_t* p) {
        uint64_t v;
        std::memcpy(&v, p, 8);
        return v;
    }
    static uint64_t Samples(const uint8_t* p, uint32_t n) {
        uint64_t h = n;
        for (uint32_t i = 0; i < 8; i++) {
            h = (h ^ Word(p + uint64_t(n - 8) * i / 7)) * 0xFF51AFD7ED558CCDull;
            h ^= h >> 33;
        }
        return h;
    }

    void Publish(uint32_t slot, uint64_t key, uint32_t off, const uint8_t* p, uint32_t bytes) {
        Shared& s = shared_[slot];
        s.seq.fetch_add(1, std::memory_order_relaxed);  // odd: being written
        std::atomic_thread_fence(std::memory_order_release);
        s.key.store(key, std::memory_order_relaxed);
        s.off.store(off, std::memory_order_relaxed);
        s.epoch.store(g_static_store.epoch, std::memory_order_relaxed);
        s.mid.store(p ? Word(p + Middle(bytes)) : 0, std::memory_order_relaxed);
        s.last.store(p ? Word(p + bytes - 8) : 0, std::memory_order_relaxed);
        s.seq.fetch_add(1, std::memory_order_release);
    }

    // the store is full, or not there yet: nothing is published until it is learnt again. Draws already recorded see the
    // epoch and read guest memory
    void StartOver() {
        if (!store_ && !(store_ = static_cast<uint8_t*>(std::malloc(kStoreBytes)))) return;
        for (uint32_t i = 0; i < kSlots; i++) {
            if (entries_[i].published) Publish(i, 0, 0, nullptr, 0);
            entries_[i] = {};
        }
        used_ = 0;
        g_static_store = {store_, store_ + kStoreBytes, g_static_store.epoch + 1};
    }

    std::array<Shared, kSlots> shared_;
    std::array<Entry, kSlots> entries_;
    uint8_t* store_ = nullptr;
    uint32_t used_ = 0, frame_ = 1;
};

}  // namespace gpu
