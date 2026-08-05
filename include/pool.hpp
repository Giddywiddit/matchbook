#pragma once

// Fixed-slab object pool with an intrusive free list. acquire/release are
// O(1) and allocation-free while capacity lasts; when every slot is in use
// a new slab (doubling total capacity) is allocated. Slabs never move, so
// outstanding pointers stay valid across growth.

#include <cstddef>
#include <memory>
#include <new>
#include <type_traits>
#include <vector>

namespace matchbook {

template <typename T>
class Pool {
    static_assert(std::is_trivially_destructible_v<T>,
                  "Pool never runs destructors on release");

    union Slot {
        Slot* next_free;
        T value;
        Slot() : next_free(nullptr) {}
    };

public:
    explicit Pool(std::size_t initial_capacity = 1 << 16) { grow(initial_capacity); }

    Pool(Pool&&) noexcept = default;
    Pool& operator=(Pool&&) noexcept = default;
    Pool(const Pool&) = delete;
    Pool& operator=(const Pool&) = delete;

    // Returns a default-constructed T in pooled storage.
    [[nodiscard]] T* acquire() {
        if (free_head_ == nullptr) grow(capacity_);
        Slot* slot = free_head_;
        free_head_ = slot->next_free;
        return ::new (static_cast<void*>(std::addressof(slot->value))) T();
    }

    void release(T* value) {
        Slot* slot = std::launder(reinterpret_cast<Slot*>(value));
        slot->next_free = free_head_;
        free_head_ = slot;
    }

    [[nodiscard]] std::size_t capacity() const { return capacity_; }

private:
    void grow(std::size_t count) {
        auto slab = std::make_unique<Slot[]>(count);
        for (std::size_t i = 0; i + 1 < count; ++i) {
            slab[i].next_free = &slab[i + 1];
        }
        slab[count - 1].next_free = free_head_;
        free_head_ = &slab[0];
        capacity_ += count;
        slabs_.push_back(std::move(slab));
    }

    std::vector<std::unique_ptr<Slot[]>> slabs_;
    Slot* free_head_ = nullptr;
    std::size_t capacity_ = 0;
};

} // namespace matchbook
