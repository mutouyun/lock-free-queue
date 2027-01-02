#pragma once

#include <atomic>
#include <new>
#include <utility>
#include <limits>
#include <tuple>
#include <cstdint>

namespace spsc {

template <typename T>
class pool {

    struct dummy_tag {};

    union node {
        T data_;
        std::atomic<node*> next_;

        explicit node(dummy_tag) noexcept
            : next_ { nullptr }
        {}

        ~node() noexcept {}

        template <typename... P>
        node(P&&... pars)
            : data_ { std::forward<P>(pars)... }
        {}
    };

    node dummy_ { dummy_tag {} };
    std::atomic<node*> head_ { &dummy_ };
    node* tail_ { &dummy_ };

public:
    ~pool() {
        auto curr = head_.load(std::memory_order_relaxed);
        while (curr != nullptr) {
            auto temp = curr->next_.load(std::memory_order_relaxed);
            if (curr != &dummy_) {
                delete curr;
            }
            curr = temp;
        }
    }

    bool empty() const {
        auto curr = head_.load(std::memory_order_acquire);
        auto next = curr->next_.load(std::memory_order_acquire);
        return next == nullptr ||
               (curr == &dummy_ && next->next_.load(std::memory_order_acquire) == nullptr);
    }

    template <typename... P>
    T* alloc(P&&... pars) {
        auto curr = head_.load(std::memory_order_relaxed);
        auto next = curr->next_.load(std::memory_order_acquire);
        if (next != nullptr) {
            head_.store(next, std::memory_order_relaxed);
            if (curr != &dummy_) {
                return ::new (&(curr->data_)) T { std::forward<P>(pars)... };
            }
            curr = next;
            next = curr->next_.load(std::memory_order_acquire);
            if (next != nullptr) {
                head_.store(next, std::memory_order_relaxed);
                return ::new (&(curr->data_)) T { std::forward<P>(pars)... };
            }
        }
        return &((new node { std::forward<P>(pars)... })->data_);
    }

    void free(void* p) {
        if (p == nullptr) return;
        auto temp = reinterpret_cast<node*>(p);
        ::new (&(temp->next_)) std::atomic<node*> { nullptr };
        tail_->next_.store(temp, std::memory_order_release);
        tail_ = temp;
    }
};

template <typename T>
class queue {

    struct node {
        T data_;
        std::atomic<node*> next_;
    } dummy_ { {}, nullptr };

    node* head_ { &dummy_ };
    node* tail_ { &dummy_ };

    pool<node> allocator_;

public:
    void quit() {}

    bool empty() const {
        return head_->next_.load(std::memory_order_relaxed) == nullptr;
    }

    bool push(T const & val) {
        auto p = allocator_.alloc(val, nullptr);
        tail_->next_.store(p, std::memory_order_release);
        tail_ = p;
        return true;
    }

    std::tuple<T, bool> pop() {
        auto curr = head_;
        auto next = curr->next_.load(std::memory_order_acquire);
        if (next == nullptr) {
            return {};
        }
        head_ = next;
        if (curr != &dummy_) {
            allocator_.free(curr);
        }
        return std::make_tuple(next->data_, true);
    }
};

template <typename T>
class qring {
public:
    using ei_t = std::uint8_t;
    using ti_t = std::uint32_t;

    enum : std::size_t {
        elem_max = (std::numeric_limits<ei_t>::max)() + 1, // 255 + 1
    };

protected:
    T block_[elem_max];

    std::atomic<ti_t> rd_ { 0 }; // read index
    std::atomic<ti_t> wt_ { 0 }; // write index

    constexpr static ei_t index_of(ti_t index) noexcept {
        return static_cast<ei_t>(index);
    }

public:
    void quit() {}

    bool empty() const {
        return index_of(rd_.load(std::memory_order_relaxed)) ==
               index_of(wt_.load(std::memory_order_acquire));
    }

    bool push(T const & val) {
        auto cur_wt = wt_.load(std::memory_order_relaxed);
        auto id_wt  = index_of(cur_wt);
        if (id_wt == index_of(rd_.load(std::memory_order_acquire) - 1)) {
            return false; // full
        }
        block_[id_wt] = val;
        wt_.store(cur_wt + 1, std::memory_order_release);
        return true;
    }

    std::tuple<T, bool> pop() {
        auto cur_rd = rd_.load(std::memory_order_relaxed);
        auto id_rd  = index_of(cur_rd);
        if (id_rd == index_of(wt_.load(std::memory_order_acquire))) {
            return {}; // empty
        }
        auto ret = std::make_tuple(block_[id_rd], true);
        rd_.store(cur_rd + 1, std::memory_order_release);
        return ret;
    }
};

} // namespace spsc
