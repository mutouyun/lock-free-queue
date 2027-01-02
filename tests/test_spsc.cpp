#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <deque>
#include <thread>
#include <tuple>
#include <vector>

#include "queue_spsc.h"
#include "queue_mpmc.h"

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            std::fprintf(stderr, "FAIL %s:%d: %s\n", __FILE__, __LINE__, #cond); \
            std::exit(1);                                                      \
        }                                                                      \
    } while (0)

namespace {

void test_spsc_pool_lifecycle() {
    // Destroying an unused pool and a pool with 1 freed node (head_ still at &dummy_)
    {
        spsc::pool<int> unused_pool;
        REQUIRE(unused_pool.empty());
    }
    {
        spsc::pool<int> one_free_pool;
        int* x = one_free_pool.alloc(7);
        REQUIRE(x != nullptr && *x == 7);
        one_free_pool.free(x);
        REQUIRE(one_free_pool.empty());
    }

    spsc::pool<int> pool;
    REQUIRE(pool.empty());

    // free(nullptr) must be ignored
    pool.free(nullptr);
    REQUIRE(pool.empty());

    // Zero-arg default construction and explicit-arg construction
    int* z = pool.alloc();
    REQUIRE(z != nullptr && *z == 0);
    int* a = pool.alloc(42);
    REQUIRE(a != nullptr && *a == 42);

    // Freeing one node keeps it as sentinel (empty stays true); second makes a node reusable
    pool.free(z);
    REQUIRE(pool.empty());
    pool.free(a);
    REQUIRE(!pool.empty());

    // Reclaim z (and advance past dummy sentinel), leaving a as sentinel
    int* r1 = pool.alloc(99);
    REQUIRE(r1 == z && *r1 == 99);
    REQUIRE(pool.empty());

    // Freeing r1 makes sentinel a immediately reusable on next alloc
    pool.free(r1);
    REQUIRE(!pool.empty());
    int* r2 = pool.alloc(100);
    REQUIRE(r2 == a && *r2 == 100);
    REQUIRE(pool.empty());
    pool.free(r2);

    // Burst alloc / free / reuse
    std::vector<int*> ptrs;
    for (int i = 0; i < 1024; ++i) {
        int* p = pool.alloc(i * 3 + 7);
        REQUIRE(*p == i * 3 + 7);
        ptrs.push_back(p);
    }
    for (int* p : ptrs) {
        pool.free(p);
    }
    REQUIRE(!pool.empty());

    std::vector<int*> reused;
    for (int i = 0; i < 1024; ++i) {
        int* p = pool.alloc(10000 - i);
        REQUIRE(*p == 10000 - i);
        reused.push_back(p);
    }
    for (int* p : reused) {
        pool.free(p);
    }

    // Multi-argument aggregate struct matching spsc::queue::node layout
    struct link_node {
        int data_;
        std::atomic<link_node*> next_;
    };
    spsc::pool<link_node> node_pool;
    link_node* n1 = node_pool.alloc(11, nullptr);
    link_node* n2 = node_pool.alloc(22, n1);
    REQUIRE(n1->data_ == 11 && n1->next_.load() == nullptr);
    REQUIRE(n2->data_ == 22 && n2->next_.load() == n1);
    node_pool.free(n1);
    node_pool.free(n2);
    link_node* n3 = node_pool.alloc(33, nullptr);
    REQUIRE(n3 == n1 && n3->data_ == 33 && n3->next_.load() == nullptr);
    node_pool.free(n3);
}

void test_spsc_queue_fifo() {
    spsc::queue<int> q;
    std::deque<int> ref;
    REQUIRE(q.empty());
    REQUIRE(!std::get<1>(q.pop()));

    // 1-by-1 alternating push/pop
    for (int i = 0; i < 2000; ++i) {
        REQUIRE(q.push(i));
        ref.push_back(i);
        REQUIRE(!q.empty());
        auto [v, ok] = q.pop();
        REQUIRE(ok && v == ref.front());
        ref.pop_front();
    }
    REQUIRE(q.empty());
    REQUIRE(!std::get<1>(q.pop()));

    // Varying burst sizes with partial drains
    const int batches[] = {1, 2, 3, 7, 16, 64, 255, 256, 513, 1024};
    int val = 10000;
    for (int b : batches) {
        for (int i = 0; i < b; ++i) {
            REQUIRE(q.push(val));
            ref.push_back(val++);
        }
        int half = b / 2;
        for (int i = 0; i < half; ++i) {
            auto [v, ok] = q.pop();
            REQUIRE(ok && v == ref.front());
            ref.pop_front();
        }
        for (int i = 0; i < half; ++i) {
            REQUIRE(q.push(val));
            ref.push_back(val++);
        }
        while (!ref.empty()) {
            auto [v, ok] = q.pop();
            REQUIRE(ok && v == ref.front());
            ref.pop_front();
        }
        REQUIRE(q.empty());
        REQUIRE(!std::get<1>(q.pop()));
    }
}

void test_spsc_qring_bounds_and_wrap() {
    spsc::qring<int> q;
    std::deque<int> ref;
    constexpr std::size_t cap = spsc::qring<int>::elem_max - 1; // 255
    REQUIRE(cap == 255);
    REQUIRE(q.empty());
    REQUIRE(!std::get<1>(q.pop()));

    // Exact capacity fill + overflow rejection
    for (std::size_t i = 0; i < cap; ++i) {
        REQUIRE(q.push(static_cast<int>(i)));
        ref.push_back(static_cast<int>(i));
    }
    REQUIRE(!q.empty());
    REQUIRE(!q.push(999999));

    // Boundary wraparound (slot 255 -> 0)
    {
        auto [v, ok] = q.pop();
        REQUIRE(ok && v == ref.front());
        ref.pop_front();
        REQUIRE(q.push(777));
        ref.push_back(777);
        REQUIRE(!q.push(888));
    }

    while (!ref.empty()) {
        auto [v, ok] = q.pop();
        REQUIRE(ok && v == ref.front());
        ref.pop_front();
    }
    REQUIRE(q.empty());
    REQUIRE(!std::get<1>(q.pop()));

    // 20,000-step pseudo-random mixed push/pop across >40 wraparounds
    std::uint32_t rng = 0x12345678u;
    int next_val = 1;
    for (int step = 0; step < 20000; ++step) {
        rng = rng * 1664525u + 1013904223u;
        bool do_push = ((rng >> 24) & 1u) != 0u;
        if (do_push) {
            bool got = q.push(next_val);
            bool exp = (ref.size() < cap);
            REQUIRE(got == exp);
            if (exp) {
                ref.push_back(next_val++);
            }
        } else {
            auto [v, ok] = q.pop();
            bool exp = !ref.empty();
            REQUIRE(ok == exp);
            if (exp) {
                REQUIRE(v == ref.front());
                ref.pop_front();
            }
        }
        REQUIRE(q.empty() == ref.empty());
    }
    while (!ref.empty()) {
        auto [v, ok] = q.pop();
        REQUIRE(ok && v == ref.front());
        ref.pop_front();
    }
    REQUIRE(q.empty());
}

template <template <typename> class Queue>
void test_spsc_concurrent(int count) {
    Queue<int> q;
    std::uint64_t sum = 0;
    bool order_ok = true;

    std::thread prod([&] {
        for (int i = 0; i < count; ++i) {
            while (!q.push(i)) {
                std::this_thread::yield();
            }
        }
        while (!q.push(-1)) {
            std::this_thread::yield();
        }
    });

    std::thread cons([&] {
        int expected = 0;
        while (true) {
            auto [v, ok] = q.pop();
            if (!ok) {
                std::this_thread::yield();
                continue;
            }
            if (v < 0) break;
            if (v != expected) order_ok = false;
            ++expected;
            sum += static_cast<std::uint64_t>(v);
        }
        if (expected != count) order_ok = false;
    });

    prod.join();
    cons.join();
    REQUIRE(order_ok);
    const std::uint64_t exp_sum = static_cast<std::uint64_t>(count) * (count - 1) / 2;
    REQUIRE(sum == exp_sum);
}

void test_spmc_and_derived() {
    constexpr int count = 100000;
    spmc::qring<int> q;
    std::vector<std::atomic<int>> seen(count);
    for (auto& s : seen) s.store(0, std::memory_order_relaxed);
    std::atomic<int> done { 0 };

    std::thread prod([&] {
        for (int i = 0; i < count; ++i) {
            while (!q.push(i)) std::this_thread::yield();
        }
        for (int c = 0; c < 2; ++c) {
            while (!q.push(-1)) std::this_thread::yield();
        }
    });

    auto consumer = [&] {
        while (done.load(std::memory_order_acquire) < 2) {
            auto [v, ok] = q.pop();
            if (!ok) {
                std::this_thread::yield();
                continue;
            }
            if (v < 0) {
                done.fetch_add(1, std::memory_order_release);
                return;
            }
            REQUIRE(v >= 0 && v < count);
            seen[v].fetch_add(1, std::memory_order_relaxed);
        }
    };

    std::thread c1(consumer), c2(consumer);
    prod.join();
    c1.join();
    c2.join();
    for (int i = 0; i < count; ++i) {
        REQUIRE(seen[i].load(std::memory_order_relaxed) == 1);
    }

    // Confirm derived MPMC ring classes compile and preserve sequential FIFO
    mpmc::qlock<int> ql;
    mpmc::qring<int> qr;
    mpmc::qring2<int> qr2;
    for (int i = 0; i < 100; ++i) {
        REQUIRE(ql.push(i));
        REQUIRE(qr.push(i));
        REQUIRE(qr2.push(i));
    }
    for (int i = 0; i < 100; ++i) {
        auto [v1, ok1] = ql.pop();
        auto [v2, ok2] = qr.pop();
        auto [v3, ok3] = qr2.pop();
        REQUIRE(ok1 && v1 == i);
        REQUIRE(ok2 && v2 == i);
        REQUIRE(ok3 && v3 == i);
    }
}

} // namespace

int main() {
    test_spsc_pool_lifecycle();
    test_spsc_queue_fifo();
    test_spsc_qring_bounds_and_wrap();
    test_spsc_concurrent<spsc::queue>(200000);
    test_spsc_concurrent<spsc::qring>(200000);
    test_spmc_and_derived();
    std::printf("PASS: test_spsc\n");
    return 0;
}
