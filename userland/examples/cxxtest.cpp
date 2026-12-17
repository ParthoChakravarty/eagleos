/*
 * EagleOS v0.22.0 C++17/20 & libstdc++ Verification (/mnt/bin/cxxtest)
 * Tests STL containers (std::vector, std::string, std::map), algorithms,
 * C++ exceptions (try/catch + stack unwinding), RTTI (dynamic_cast/typeid),
 * and multi-core SMP std::thread + std::mutex when libstdc++ POSIX threads are active.
 */
#include <algorithm>
#include <atomic>
#include <cstdio>
#include <iostream>
#include <map>
#include <memory>
#include <stdexcept>
#include <string>
#include <typeinfo>
#include <vector>

#if defined(_GLIBCXX_HAS_GTHREADS)
#include <mutex>
#include <thread>
#endif

struct Shape {
    virtual ~Shape() = default;
    virtual int area() const = 0;
    virtual std::string name() const = 0;
};

struct Rect final : Shape {
    int w, h;
    Rect(int w_, int h_) : w(w_), h(h_) {}
    int area() const override { return w * h; }
    std::string name() const override { return "Rect"; }
};

static int risky_divide(int a, int b)
{
    if (b == 0) {
        throw std::runtime_error("division by zero");
    }
    return a / b;
}

int main()
{
    std::cout << "=== EagleOS v0.22.0 C++20 / libstdc++ Verification ===\n";

    /* 1. STL containers + algorithms + std::string */
    std::vector<int> v = { 42, 7, 19, 1, 99, 13 };
    std::sort(v.begin(), v.end());
    if (v.front() != 1 || v.back() != 99 || v.size() != 6U) {
        std::cerr << "FAIL: std::vector / std::sort mismatch\n";
        return 1;
    }
    std::map<std::string, int> kv;
    kv["eagle"] = 21;
    kv["os"] = 1;
    if (kv["eagle"] + kv["os"] != 22) {
        std::cerr << "FAIL: std::map mismatch\n";
        return 1;
    }
    std::cout << "  [PASS] STL containers (std::vector, std::string, std::map, std::sort)\n";

    /* 2. Smart pointers + RTTI (dynamic_cast / typeid) */
    std::unique_ptr<Shape> s = std::make_unique<Rect>(6, 7);
    auto *rp = dynamic_cast<Rect *>(s.get());
    if (!rp || rp->area() != 42 || s->name() != "Rect" || typeid(*s) != typeid(Rect)) {
        std::cerr << "FAIL: RTTI / unique_ptr check failed\n";
        return 1;
    }
    std::cout << "  [PASS] Smart pointers & RTTI (unique_ptr, dynamic_cast, typeid)\n";

    /* 3. C++ exceptions & DWARF stack unwinding */
    bool caught = false;
    try {
        volatile int x = risky_divide(10, 0);
        (void)x;
    } catch (const std::runtime_error &e) {
        if (std::string(e.what()) == "division by zero") {
            caught = true;
        }
    }
    if (!caught) {
        std::cerr << "FAIL: C++ exception unwinding did not catch runtime_error\n";
        return 1;
    }
    std::cout << "  [PASS] C++ exceptions & DWARF unwinding (try/catch std::runtime_error)\n";

    /* 4. Multi-core SMP std::thread + std::mutex */
#if defined(_GLIBCXX_HAS_GTHREADS)
    std::mutex mtx;
    int protected_sum = 0;
    std::atomic<int> atomic_sum{0};
    std::vector<std::thread> workers;
    for (int t = 0; t < 4; ++t) {
        workers.emplace_back([&, t]() {
            int local = 0;
            for (int i = 0; i < 500; ++i) {
                local += (i & 3) + 1;
                atomic_sum.fetch_add(1, std::memory_order_relaxed);
            }
            std::lock_guard<std::mutex> lk(mtx);
            protected_sum += local + t;
        });
    }
    for (auto &th : workers) { th.join(); }
    if (atomic_sum.load() != 2000 || protected_sum != (4 * 1250 + 6)) {
        std::cerr << "FAIL: std::thread / std::mutex mismatch (atomic="
                  << atomic_sum.load() << ", sum=" << protected_sum << ")\n";
        return 1;
    }
    std::cout << "  [PASS] SMP std::thread + std::mutex + std::atomic (4 threads, 2000 ops)\n";
#else
    std::cout << "  [INFO] libstdc++ built with single-thread model (std::thread skipped)\n";
#endif

    std::cout << "All v0.22.0 C++20 / libstdc++ tests PASSED!\n";
    return 0;
}
