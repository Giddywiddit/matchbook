#pragma once

// Open-addressing hash map OrderId -> T*: linear probing, power-of-two
// capacity, backward-shift deletion (no tombstones, so long-running
// cancel-heavy workloads never degrade or force rehashes at steady state).
// value == nullptr marks an empty slot; stored pointers are never null.

#include "order.hpp"

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <vector>

namespace matchbook {

template <typename T>
class IdMap {
public:
    explicit IdMap(std::size_t initial_slots = 1 << 17) {
        std::size_t n = 16;
        while (n < initial_slots) n <<= 1;
        slots_.resize(n);
    }

    // Returns false (and stores nothing) if the id is already present.
    bool insert(OrderId id, T* value) {
        assert(value != nullptr);
        if ((size_ + 1) * 10 >= slots_.size() * 7) rehash(slots_.size() * 2);
        std::size_t i = home(id);
        while (slots_[i].value != nullptr) {
            if (slots_[i].key == id) return false;
            i = next(i);
        }
        slots_[i] = {id, value};
        ++size_;
        return true;
    }

    [[nodiscard]] T* find(OrderId id) const {
        std::size_t i = home(id);
        while (slots_[i].value != nullptr) {
            if (slots_[i].key == id) return slots_[i].value;
            i = next(i);
        }
        return nullptr;
    }

    [[nodiscard]] bool contains(OrderId id) const { return find(id) != nullptr; }

    bool erase(OrderId id) {
        std::size_t i = home(id);
        while (slots_[i].value != nullptr) {
            if (slots_[i].key == id) {
                backward_shift(i);
                --size_;
                return true;
            }
            i = next(i);
        }
        return false;
    }

    [[nodiscard]] std::size_t size() const { return size_; }

private:
    struct Slot {
        OrderId key{};
        T* value = nullptr;
    };

    [[nodiscard]] std::size_t mask() const { return slots_.size() - 1; }
    [[nodiscard]] std::size_t next(std::size_t i) const { return (i + 1) & mask(); }

    [[nodiscard]] std::size_t home(OrderId id) const {
        // splitmix64 finalizer: cheap, well-mixed.
        std::uint64_t x = id;
        x ^= x >> 30;
        x *= 0xbf58476d1ce4e5b9ULL;
        x ^= x >> 27;
        x *= 0x94d049bb133111ebULL;
        x ^= x >> 31;
        return static_cast<std::size_t>(x) & mask();
    }

    // Standard linear-probing deletion: shift back any element whose home
    // slot lies cyclically at or before the hole, preserving probe chains.
    void backward_shift(std::size_t hole) {
        std::size_t j = hole;
        while (true) {
            j = next(j);
            if (slots_[j].value == nullptr) break;
            const std::size_t h = home(slots_[j].key);
            const bool movable = j > hole ? (h <= hole || h > j) : (h <= hole && h > j);
            if (movable) {
                slots_[hole] = slots_[j];
                hole = j;
            }
        }
        slots_[hole] = Slot{};
    }

    void rehash(std::size_t new_size) {
        std::vector<Slot> old = std::move(slots_);
        slots_.assign(new_size, Slot{});
        size_ = 0;
        for (const Slot& s : old) {
            if (s.value != nullptr) {
                std::size_t i = home(s.key);
                while (slots_[i].value != nullptr) i = next(i);
                slots_[i] = s;
                ++size_;
            }
        }
    }

    std::vector<Slot> slots_;
    std::size_t size_ = 0;
};

} // namespace matchbook
