// cxxtest: C++17 on NSK, feature by feature. See docs/CXX.md.
//
// One line is printed for each part of the C++ runtime and library, and
// "cxxtest: PASSED" or "cxxtest: FAILED" at the very end. The end is later
// than usual: the verdict is given by a function that runs after main() has
// returned and every destructor has run, because that the destructors run,
// and in the right order, is part of the test.
//
//   global constructors and destructors   .init_array, __cxa_atexit, atexit, .fini_array
//   new and delete                        on malloc(); arrays, over-aligned, nothrow
//   static locals                         __cxa_guard_*: one initialisation, however many threads
//   thread_local                          a copy per thread, destroyed when the thread ends
//   libc++                                vector, string, array, map, algorithms, smart pointers, ...
//   std::thread and friends               mutex, condition_variable, atomic, call_once, chrono, future
//   the C library underneath              pthread_once, keys, recursive mutexes, detach, clockwait
//   no exceptions                         what would throw ends the program with abort()
//
// As a self test it reports with a pulse (2: passed, 3: failed), like utest.
#ifdef __USAGE
%C - test C++17 support: constructors, new, thread_local, libc++, std::thread

%C            run the tests
%C --throw    index a vector out of range: must end in abort(), as there are no exceptions
#endif
#include <algorithm>
#include <any>
#include <array>
#include <atomic>
#include <bitset>
#include <charconv>
#include <chrono>
#include <cmath>
#include <condition_variable>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <functional>
#include <future>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <new>
#include <numeric>
#include <optional>
#include <random>
#include <set>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <thread>
#include <tuple>
#include <unordered_map>
#include <variant>
#include <vector>

#include <errno.h>
#include <nsk.h>
#include <pthread.h>
#include <unistd.h>

using namespace std::chrono_literals;

static int checks, failed, part_failed;
static int note;                        // where a self test reports: init's connection

#define CHECK(c) do { checks++; if (!(c)) { failed++; part_failed++; \
    printf("  FAILED: %s (line %d)\n", #c, __LINE__); } } while (0)

static uint64_t last;                   // when the part before this one was done

static void part(const char *name, const char *what)
{
    uint64_t now = ClockTime();
    printf("cxxtest: %-22s %s%s (%lu ms)\n", name, part_failed ? "FAILED: " : "ok: ", what,
           (unsigned long)((now - last) / 1000000));
    last = now;
    part_failed = 0;
}

// ---- global constructors and destructors -------------------------------------------

static int ctor_order, dtor_order;      // counted up as each runs
static int first_dtor_at, second_dtor_at, atexit_at, main_tls_dtor_at;

struct Global {
    int made_at, *gone_at;
    std::string name;                   // a member with its own constructor and heap memory
    Global(const char *n, int *gone) : made_at(++ctor_order), gone_at(gone), name(n) {}
    ~Global() { *gone_at = ++dtor_order; }
};

static Global first_global("first", &first_dtor_at);
static Global second_global("second", &second_dtor_at);
static std::vector<int> global_vector = { 3, 1, 4, 1, 5, 9, 2, 6 };     // built before main()
static int by_function = [] { return ctor_order * 100; }();             // any expression will do

static int constructor_function_ran;
__attribute__((constructor)) static void constructor_function() { constructor_function_ran = 1; }

static void at_exit_function() { atexit_at = ++dtor_order; }

// The last thing to run: after exit() has run the atexit() functions and
// the destructors. It gives the verdict.
__attribute__((destructor)) static void verdict()
{
    // exit() destroys main's thread_local objects, then goes back through
    // what was registered: atexit() in main came last, so it runs first;
    // the globals go in the opposite order of their construction.
    CHECK(main_tls_dtor_at == 1);
    CHECK(atexit_at == 2);
    CHECK(second_dtor_at == 3 && first_dtor_at == 4);
    part("destructors at exit", "thread_local of main, atexit(), globals in reverse order, .fini_array");
    printf("cxxtest: %s (%d checks, %d failed)\n", failed ? "FAILED" : "PASSED", checks, failed);
    MsgSendPulse(note, 10, failed ? 3 : 2, checks);
}

static void t_globals()
{
    CHECK(first_global.made_at == 1 && second_global.made_at == 2 && second_global.name == "second");
    CHECK(global_vector.size() == 8 && global_vector[5] == 9 && by_function == 200);
    CHECK(constructor_function_ran == 1 && dtor_order == 0);
    CHECK(atexit(at_exit_function) == 0);
    part("global constructors", "objects, a vector and a lambda initialised before main()");
}

// ---- new and delete ---------------------------------------------------------------

struct Counted {
    static int alive;
    int value;
    Counted() : value(7) { alive++; }
    ~Counted() { alive--; }
};
int Counted::alive;

struct alignas(64) Wide { char bytes[64]; };
struct alignas(4096) Page { char bytes[4096]; };

static void t_new()
{
    Counted *one = new Counted;
    CHECK(Counted::alive == 1 && one->value == 7);
    delete one;
    Counted *many = new Counted[10];
    CHECK(Counted::alive == 10 && many[9].value == 7);
    delete[] many;
    CHECK(Counted::alive == 0);

    int *zeroed = new int[1000]();
    CHECK(std::all_of(zeroed, zeroed + 1000, [](int v) { return v == 0; }));
    delete[] zeroed;

    Wide *wide = new Wide;                              // operator new(size_t, align_val_t)
    Page *page = new Page[2];
    CHECK((reinterpret_cast<uintptr_t>(wide) & 63) == 0 && (reinterpret_cast<uintptr_t>(page) & 4095) == 0);
    memset(page, 0x5a, sizeof(Page) * 2);
    delete wide;
    delete[] page;

    char *big = new (std::nothrow) char[4 << 20];       // a mapping of its own
    CHECK(big != nullptr);
    if (big) {
        big[0] = big[(4 << 20) - 1] = 1;
        delete[] big;
    }
    CHECK(new (std::nothrow) char[size_t(1) << 46] == nullptr);    // too much: null, not abort

    alignas(Counted) unsigned char room[sizeof(Counted)];
    Counted *placed = new (room) Counted;
    CHECK(Counted::alive == 1);
    placed->~Counted();

    void *raw = aligned_alloc(256, 1000);               // the C functions underneath
    CHECK(raw && (reinterpret_cast<uintptr_t>(raw) & 255) == 0);
    raw = realloc(raw, 5000);
    CHECK(raw != nullptr);
    free(raw);
    part("new and delete", "objects, arrays, alignas(64) and alignas(4096), nothrow, placement");
}

// ---- static locals ----------------------------------------------------------------

static std::atomic<int> slow_made;

struct Slow {
    int value;
    Slow() {
        slow_made++;
        std::this_thread::sleep_for(30ms);              // long enough for the others to arrive
        value = 99;
    }
};

static Slow &the_slow_one()
{
    static Slow slow;                                   // __cxa_guard_acquire, __cxa_guard_release
    return slow;
}

static int counter_next()
{
    static int n = [] { return 40; }();
    return ++n;
}

static void t_static_local()
{
    std::array<Slow *, 4> seen{};
    std::array<int, 4> value{};
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; i++)
        threads.emplace_back([&, i] {
            seen[i] = &the_slow_one();
            value[i] = seen[i]->value;                  // 99 only once the constructor is through
        });
    for (auto &t : threads)
        t.join();
    CHECK(slow_made == 1);
    CHECK(seen[0] == seen[1] && seen[1] == seen[2] && seen[2] == seen[3]);
    CHECK(value[0] == 99 && value[1] == 99 && value[2] == 99 && value[3] == 99);
    CHECK(counter_next() == 41 && counter_next() == 42);
    part("static locals", "one construction with four threads asking at once");
}

// ---- thread_local -----------------------------------------------------------------

static std::atomic<int> tls_made, tls_gone;
static std::mutex tls_lock;
static std::vector<int> tls_gone_order;         // which thread's object went, in order

struct PerThread {
    int id = 0;
    std::string text;
    PerThread() : text("thread-local") { tls_made++; }
    ~PerThread()
    {
        tls_gone++;
        if (id == 1000)
            main_tls_dtor_at = ++dtor_order;            // the main thread's: at exit()
        else {
            std::lock_guard<std::mutex> hold(tls_lock);
            tls_gone_order.push_back(id);
        }
    }
};

static thread_local PerThread per_thread;       // constructed on first use in each thread
static thread_local int plain_tls = 42;         // .tdata: the kernel copies it for each thread
static thread_local int zero_tls;               // .tbss
static thread_local std::vector<int> tls_vector = { 1, 2, 3 };

static void t_thread_local()
{
    per_thread.id = 1000;
    plain_tls = 1;
    zero_tls = 2;
    tls_vector.push_back(4);
    CHECK(tls_made == 1 && per_thread.text == "thread-local");

    std::array<PerThread *, 3> where{};
    std::array<int, 3> saw{};
    for (int round = 0; round < 3; round++) {           // one after the other: the order is known
        std::thread t([&, round] {
            saw[round] = plain_tls * 1000 + zero_tls * 100 + static_cast<int>(tls_vector.size());
            plain_tls += round;
            per_thread.id = round;
            tls_vector.push_back(round);
            where[round] = &per_thread;
        });
        t.join();
        CHECK(tls_gone == round + 1);                   // destroyed before join() returned
    }
    CHECK(tls_made == 4 && tls_gone == 3);
    CHECK(saw[0] == 42003 && saw[1] == 42003 && saw[2] == 42003);       // each began afresh
    CHECK(where[0] != &per_thread && where[1] != &per_thread);
    CHECK(tls_gone_order == (std::vector<int>{ 0, 1, 2 }));
    CHECK(plain_tls == 1 && zero_tls == 2 && tls_vector.size() == 4 && per_thread.id == 1000);

    // a thread that ends with pthread_exit() has its objects destroyed too
    pthread_t p;
    pthread_create(&p, nullptr, [](void *) -> void * {
        per_thread.id = 7;
        pthread_exit(nullptr);
    }, nullptr);
    pthread_join(p, nullptr);
    CHECK(tls_gone == 4 && tls_gone_order.back() == 7);
    part("thread_local", "a copy per thread, constructed on first use, destroyed when the thread ends");
}

// ---- libc++: containers, strings, algorithms ---------------------------------------

struct Shape {
    virtual ~Shape() = default;
    virtual double area() const = 0;
};
struct Circle : Shape {
    double r;
    explicit Circle(double radius) : r(radius) {}
    double area() const override { return M_PI * r * r; }
};
struct Square : Shape {
    double side;
    explicit Square(double s) : side(s) {}
    double area() const override { return side * side; }
};

static void t_containers()
{
    std::vector<int> v;
    for (int i = 0; i < 1000; i++)
        v.push_back(i * 7919 % 1000);                   // 7919 is prime: a permutation
    std::sort(v.begin(), v.end());
    CHECK(v.size() == 1000 && v.front() == 0 && v.back() == 999 && std::is_sorted(v.begin(), v.end()));
    CHECK(std::accumulate(v.begin(), v.end(), 0) == 499500);
    v.erase(std::remove_if(v.begin(), v.end(), [](int x) { return x % 2; }), v.end());
    CHECK(v.size() == 500 && std::binary_search(v.begin(), v.end(), 500) && !std::binary_search(v.begin(), v.end(), 501));
    std::vector<std::vector<std::string>> nested(3, std::vector<std::string>(2, "x"));
    nested[1][1] += "yz";
    CHECK(nested[1][1] == "xyz" && nested[2][0] == "x");

    std::array<int, 5> a = { 5, 3, 1, 4, 2 };
    std::sort(a.begin(), a.end(), std::greater<int>());
    CHECK(a[0] == 5 && a[4] == 1 && a.size() == 5 && *std::min_element(a.begin(), a.end()) == 1);

    std::map<std::string, int> ages = { { "carol", 41 }, { "alice", 30 }, { "bob", 25 } };
    ages["dave"] = 52;
    CHECK(ages.size() == 4 && ages.begin()->first == "alice" && ages.count("erin") == 0 && ages.at("bob") == 25);
    std::unordered_map<int, std::string> names;
    for (int i = 0; i < 500; i++)
        names[i] = std::to_string(i * i);
    CHECK(names.size() == 500 && names[22] == "484" && names.find(1000) == names.end());
    std::set<int> s(v.begin(), v.end());
    std::deque<int> d = { 1, 2, 3 };
    d.push_front(0);
    std::list<int> l(d.begin(), d.end());
    l.reverse();
    CHECK(s.size() == 500 && *s.rbegin() == 998 && d.front() == 0 && l.front() == 3);
    std::bitset<70> bits;
    bits.set(69).set(3);
    CHECK(bits.count() == 2 && bits.test(69) && bits.to_string().size() == 70);
    part("containers", "vector, array, map, unordered_map, set, deque, list, bitset; sort and friends");
}

static void t_strings()
{
    std::string s = "hello";
    s += ", ";
    s.append("world").push_back('!');
    CHECK(s == "hello, world!" && s.size() == 13 && s.find("world") == 7 && s.substr(7, 5) == "world");
    std::string big(5000, 'x');                         // past the small-string buffer: heap
    big.replace(10, 3, "abc");
    CHECK(big.size() == 5000 && big.compare(10, 3, "abc") == 0 && big.rfind('c') == 12);
    std::string_view view = s;
    CHECK(view.substr(0, 5) == "hello" && view.back() == '!');

    CHECK(std::to_string(-12345) == "-12345" && std::to_string(18446744073709551615ULL) == "18446744073709551615");
    CHECK(std::stoi("  42abc") == 42 && std::stol("-7") == -7 && std::stoull("ff", nullptr, 16) == 255);
    CHECK(std::stod("2.5e3") == 2500.0 && std::stof("0.5") == 0.5f);
    CHECK(std::to_string(3.25) == "3.250000");          // through snprintf("%f")

    char buf[64];
    auto r = std::to_chars(buf, buf + sizeof(buf), 0.1);        // the shortest digits that read back
    CHECK(r.ec == std::errc() && std::string(buf, r.ptr) == "0.1");
    r = std::to_chars(buf, buf + sizeof(buf), 1.0 / 3.0);
    CHECK(std::string(buf, r.ptr) == "0.3333333333333333");
    r = std::to_chars(buf, buf + sizeof(buf), -255, 16);
    CHECK(std::string(buf, r.ptr) == "-ff");
    int parsed = 0;
    std::string_view number = "1234x", huge = "99999999999";
    auto f = std::from_chars(number.data(), number.data() + number.size(), parsed);
    CHECK(f.ec == std::errc() && parsed == 1234 && *f.ptr == 'x');
    CHECK(std::from_chars(huge.data(), huge.data() + huge.size(), parsed).ec == std::errc::result_out_of_range);
    snprintf(buf, sizeof(buf), "%s has %zu characters; pi is %.5f", s.c_str(), s.size(), M_PI);
    CHECK(std::string(buf) == "hello, world! has 13 characters; pi is 3.14159");
    part("strings", "string, string_view, to_string, stoi and stod, to_chars and from_chars");
}

static void t_utilities()
{
    auto circle = std::make_unique<Circle>(1.0);
    std::vector<std::unique_ptr<Shape>> shapes;
    shapes.push_back(std::move(circle));
    shapes.push_back(std::make_unique<Square>(2.0));
    double total = 0;
    for (const auto &shape : shapes)
        total += shape->area();                         // virtual calls
    CHECK(!circle && std::fabs(total - (M_PI + 4.0)) < 1e-12);

    std::weak_ptr<Counted> weak;
    {
        auto shared = std::make_shared<Counted>();
        auto second = shared;
        weak = shared;
        CHECK(shared.use_count() == 2 && Counted::alive == 1 && !weak.expired());
    }
    CHECK(Counted::alive == 0 && weak.expired() && !weak.lock());

    std::optional<std::string> maybe;
    CHECK(!maybe && maybe.value_or("none") == "none");
    maybe = "some";
    CHECK(maybe && *maybe == "some" && maybe->size() == 4);

    std::function<int(int)> twice = [](int x) { return 2 * x; };
    int base = 10;
    std::function<int(int)> add = [base](int x) { return base + x; };
    std::function<int(int)> none;
    CHECK(twice(21) == 42 && add(5) == 15 && !none && std::invoke(twice, 4) == 8);
    auto bound = std::bind(std::plus<int>(), std::placeholders::_1, 100);
    CHECK(bound(1) == 101);

    std::variant<int, std::string, double> var = 5;
    CHECK(std::holds_alternative<int>(var) && std::get<int>(var) == 5);
    var = std::string("text");
    size_t length = std::visit([](const auto &x) -> size_t {
        if constexpr (std::is_same_v<std::decay_t<decltype(x)>, std::string>) return x.size();
        else return 0;
    }, var);
    CHECK(length == 4 && var.index() == 1 && std::get_if<double>(&var) == nullptr);
    std::any thing = 3.5;                               // works without RTTI
    CHECK(thing.has_value() && std::any_cast<double>(&thing) && *std::any_cast<double>(&thing) == 3.5 &&
          std::any_cast<int>(&thing) == nullptr);

    auto [quot, rem, name] = std::make_tuple(17 / 5, 17 % 5, std::string("tuple"));
    CHECK(quot == 3 && rem == 2 && name == "tuple");
    std::pair<int, const char *> p = std::minmax({ 4, 9, 2 }).first == 2 ? std::make_pair(1, "min") : std::make_pair(0, "?");
    CHECK(p.first == 1);

    std::mt19937 engine(5489);                          // the standard's own check value
    for (int i = 0; i < 9999; i++)
        engine();
    CHECK(engine() == 4123659995u);
    std::uniform_int_distribution<int> dice(1, 6);
    std::uniform_real_distribution<double> unit(0.0, 1.0);
    bool in_range = true;
    for (int i = 0; i < 1000; i++) {
        int roll = dice(engine);
        double u = unit(engine);
        in_range = in_range && roll >= 1 && roll <= 6 && u >= 0.0 && u < 1.0;
    }
    CHECK(in_range);
    CHECK(std::sqrt(2.0) * std::sqrt(2.0) - 2.0 < 1e-15 && std::hypot(3.0f, 4.0f) == 5.0f && std::isnan(std::nan("")) &&
          std::abs(std::sin(M_PI / 6) - 0.5) < 1e-15 && std::pow(2.0, 0.5) == std::sqrt(2.0) && std::lround(2.5) == 3);
    part("memory and utilities", "unique_ptr, shared_ptr, optional, function, variant, any, tuple, random, cmath");
}

// ---- std::thread and the synchronisation primitives ---------------------------------

static void t_threads()
{
    // mutex and lock_guard: without the lock the sum would come out short
    std::mutex m;
    long plain = 0;
    std::atomic<long> atomic{ 0 };
    {
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; i++)
            threads.emplace_back([&] {
                for (int k = 0; k < 1000; k++) {        // each fought-over lock is a kernel call
                    std::lock_guard<std::mutex> hold(m);
                    plain++;
                }
                for (int k = 0; k < 20000; k++)
                    atomic.fetch_add(1, std::memory_order_relaxed);
            });
        for (auto &t : threads)
            t.join();
    }
    CHECK(plain == 4000 && atomic == 80000);
    std::atomic<int> word{ 5 };
    int expected = 5;
    CHECK(word.compare_exchange_strong(expected, 6) && word.exchange(9) == 6 && word.load() == 9 &&
          std::atomic<long>().is_lock_free());
    std::atomic_flag flag = ATOMIC_FLAG_INIT;
    CHECK(!flag.test_and_set() && flag.test_and_set());

    // condition_variable: a queue between a producer and two consumers
    std::condition_variable cv;
    std::deque<int> queue;
    bool done = false;
    long consumed = 0;
    int taken[2] = { 0, 0 };
    auto consumer = [&](int who) {
        std::unique_lock<std::mutex> lock(m);
        for (;;) {
            cv.wait(lock, [&] { return done || !queue.empty(); });
            if (queue.empty())
                return;
            consumed += queue.front();
            queue.pop_front();
            taken[who]++;
        }
    };
    std::thread c0(consumer, 0), c1(consumer, 1);
    for (int i = 1; i <= 200; i++) {
        {
            std::lock_guard<std::mutex> hold(m);
            queue.push_back(i);
        }
        cv.notify_one();
        if (i % 50 == 0)
            std::this_thread::yield();
    }
    {
        std::lock_guard<std::mutex> hold(m);
        done = true;
    }
    cv.notify_all();
    c0.join();
    c1.join();
    CHECK(consumed == 200 * 201 / 2 && taken[0] + taken[1] == 200);

    // waits that time out, on the steady clock (CLOCK_MONOTONIC underneath)
    {
        std::unique_lock<std::mutex> lock(m);
        auto before = std::chrono::steady_clock::now();
        bool woke = cv.wait_for(lock, 50ms, [] { return false; });
        auto waited = std::chrono::steady_clock::now() - before;
        CHECK(!woke && waited >= 50ms && waited < 500ms);
        before = std::chrono::steady_clock::now();
        CHECK(cv.wait_until(lock, before + 20ms) == std::cv_status::timeout);
        CHECK(std::chrono::steady_clock::now() - before >= 20ms);
        CHECK(cv.wait_until(lock, std::chrono::system_clock::now() + 20ms) == std::cv_status::timeout);
    }
    auto before = std::chrono::steady_clock::now();
    std::this_thread::sleep_for(30ms);
    auto slept = std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - before);
    CHECK(slept >= 30ms && slept < 300ms);
    std::this_thread::sleep_until(std::chrono::steady_clock::now() + 5ms);
    auto wall = std::chrono::system_clock::now();
    CHECK(std::chrono::system_clock::to_time_t(wall) == time(nullptr) || std::chrono::system_clock::to_time_t(wall) + 1 == time(nullptr));
    CHECK(std::chrono::duration_cast<std::chrono::milliseconds>(1500us).count() == 1 && 2h + 30min == 150min);

    // call_once, recursive and timed mutexes, a reader-writer lock
    std::once_flag once;
    std::atomic<int> once_ran{ 0 };
    std::recursive_mutex again;
    std::timed_mutex timed;
    std::shared_mutex rw;
    int depth_reached = 0, readers_inside = 0, most_readers = 0;
    std::function<void(int)> nest = [&](int depth) {
        std::lock_guard<std::recursive_mutex> hold(again);
        if (depth < 5)
            nest(depth + 1);
        else
            depth_reached = depth;
    };
    timed.lock();
    bool got_it = true, got_it_later = false;
    {
        std::vector<std::thread> threads;
        for (int i = 0; i < 4; i++)
            threads.emplace_back([&] {
                std::call_once(once, [&] { once_ran++; std::this_thread::sleep_for(5ms); });
                nest(0);
                std::shared_lock<std::shared_mutex> reading(rw);
                std::lock_guard<std::mutex> hold(m);
                most_readers = std::max(most_readers, ++readers_inside);
                m.unlock();
                std::this_thread::sleep_for(10ms);      // the readers overlap here
                m.lock();
                readers_inside--;
            });
        threads.emplace_back([&] {
            got_it = timed.try_lock_for(20ms);          // held by main: must give up
            got_it_later = timed.try_lock_for(2s);      // main lets go meanwhile
            if (got_it_later)
                timed.unlock();
        });
        std::this_thread::sleep_for(60ms);
        timed.unlock();
        for (auto &t : threads)
            t.join();
    }
    CHECK(once_ran == 1 && depth_reached == 5 && !got_it && got_it_later);
    CHECK(most_readers >= 2);
    {
        std::unique_lock<std::shared_mutex> writing(rw);            // alone now
        std::unique_lock<std::recursive_mutex> a(again, std::try_to_lock), b(again, std::try_to_lock);
        CHECK(a.owns_lock() && b.owns_lock());
        std::mutex other;
        std::scoped_lock both(m, other);                            // two at once, no deadlock
    }

    // futures: a value from another thread; a detached thread; ids
    std::promise<int> promise;
    std::future<int> future = promise.get_future();
    std::thread giver([&] { std::this_thread::sleep_for(5ms); promise.set_value(1234); });
    CHECK(future.wait_for(1ms) == std::future_status::timeout && future.get() == 1234);
    giver.join();
    auto async_result = std::async(std::launch::async, [](int a, int b) { return a * b; }, 6, 7);
    std::packaged_task<std::string(int)> task([](int n) { return std::string(n, '*'); });
    auto task_result = task.get_future();
    std::thread(std::move(task), 3).join();
    CHECK(async_result.get() == 42 && task_result.get() == "***");

    std::atomic<int> detached_ran{ 0 };
    std::thread::id main_id = std::this_thread::get_id(), other_id;
    std::thread loose([&] { other_id = std::this_thread::get_id(); detached_ran = 1; });
    loose.detach();
    for (int i = 0; i < 200 && !detached_ran; i++)
        std::this_thread::sleep_for(1ms);
    CHECK(detached_ran == 1 && !loose.joinable() && other_id != main_id && other_id != std::thread::id());
    CHECK(std::thread::hardware_concurrency() >= 1);
    // threads come and go: their kernel slots must be given back (32 at a time at most)
    std::atomic<int> ran{ 0 };
    for (int i = 0; i < 100; i++) {
        std::thread t([&] { ran++; });
        if (i % 2)
            t.join();
        else {
            t.detach();
            std::this_thread::sleep_for(1ms);
        }
    }
    std::this_thread::sleep_for(5ms);
    CHECK(ran == 100);
    char line[100];
    snprintf(line, sizeof(line), "mutex, condition_variable, atomic, call_once, shared_mutex, future; %u CPUs",
             std::thread::hardware_concurrency());
    part("std::thread", line);
}

// ---- what the C library gained for all this: the pthread calls under libc++ ---------

static pthread_once_t c_once = PTHREAD_ONCE_INIT;
static std::atomic<int> c_once_ran, key_dtor_calls, key_dtor_sum;

static void t_pthread()
{
    // pthread_once from several threads; thread-specific data with a destructor
    static pthread_key_t key;
    CHECK(pthread_key_create(&key, [](void *value) {
        key_dtor_calls++;
        key_dtor_sum += static_cast<int>(reinterpret_cast<intptr_t>(value));
    }) == 0);
    auto body = [](void *arg) -> void * {
        pthread_once(&c_once, [] { c_once_ran++; usleep(5000); });
        intptr_t mine = reinterpret_cast<intptr_t>(arg);
        if (pthread_getspecific(key) != nullptr)        // nothing yet in a new thread
            return reinterpret_cast<void *>(-1);
        pthread_setspecific(key, reinterpret_cast<void *>(mine));
        usleep(2000);
        return pthread_getspecific(key);                // our own value, not a neighbour's
    };
    pthread_t t[4];
    bool own_values = true;
    for (intptr_t i = 0; i < 4; i++)
        CHECK(pthread_create(&t[i], nullptr, body, reinterpret_cast<void *>(i + 1)) == 0);
    for (intptr_t i = 0; i < 4; i++) {
        void *result = nullptr;
        CHECK(pthread_join(t[i], &result) == 0);
        own_values = own_values && reinterpret_cast<intptr_t>(result) == i + 1;
    }
    CHECK(own_values && c_once_ran == 1 && key_dtor_calls == 4 && key_dtor_sum == 10);
    CHECK(pthread_getspecific(key) == nullptr && pthread_key_delete(key) == 0 && pthread_key_delete(key) == EINVAL);

    // a recursive mutex made with an attribute; an ordinary one says EDEADLK
    pthread_mutexattr_t attr;
    pthread_mutex_t rec, plain = PTHREAD_MUTEX_INITIALIZER;
    int type = -1;
    pthread_mutexattr_init(&attr);
    CHECK(pthread_mutexattr_settype(&attr, PTHREAD_MUTEX_RECURSIVE) == 0 &&
          pthread_mutexattr_gettype(&attr, &type) == 0 && type == PTHREAD_MUTEX_RECURSIVE);
    pthread_mutex_init(&rec, &attr);
    CHECK(pthread_mutex_lock(&rec) == 0 && pthread_mutex_lock(&rec) == 0 && pthread_mutex_trylock(&rec) == 0);
    struct Probe { pthread_mutex_t *m; int result; } probe = { &rec, -1 };
    auto try_it = [](void *arg) -> void * {
        Probe *p = static_cast<Probe *>(arg);
        p->result = pthread_mutex_trylock(p->m);
        if (p->result == 0)
            pthread_mutex_unlock(p->m);
        return nullptr;
    };
    pthread_t prober;
    pthread_mutex_unlock(&rec);
    pthread_mutex_unlock(&rec);                         // still held once
    pthread_create(&prober, nullptr, try_it, &probe);
    pthread_join(prober, nullptr);
    CHECK(probe.result == EBUSY);
    CHECK(pthread_mutex_unlock(&rec) == 0);             // free now
    pthread_create(&prober, nullptr, try_it, &probe);
    pthread_join(prober, nullptr);
    CHECK(probe.result == 0 && pthread_mutex_unlock(&rec) == EPERM && pthread_mutex_destroy(&rec) == 0);
    CHECK(pthread_mutex_lock(&plain) == 0 && pthread_mutex_lock(&plain) == EDEADLK && pthread_mutex_unlock(&plain) == 0);

    // a wait on the monotonic clock: by the call, and by the condition variable's attribute
    pthread_cond_t cond;
    pthread_condattr_t cattr;
    pthread_condattr_init(&cattr);
    CHECK(pthread_condattr_setclock(&cattr, CLOCK_MONOTONIC) == 0 && pthread_cond_init(&cond, &cattr) == 0);
    struct timespec now, until;
    clock_gettime(CLOCK_MONOTONIC, &now);
    until = now;
    until.tv_nsec += 20 * 1000 * 1000;
    if (until.tv_nsec >= 1000000000L) { until.tv_sec++; until.tv_nsec -= 1000000000L; }
    pthread_mutex_lock(&plain);
    CHECK(pthread_cond_timedwait(&cond, &plain, &until) == ETIMEDOUT);
    CHECK(pthread_cond_clockwait(&cond, &plain, CLOCK_MONOTONIC, &until) == ETIMEDOUT);   // already past
    pthread_mutex_unlock(&plain);
    struct timespec after;
    clock_gettime(CLOCK_MONOTONIC, &after);
    long waited_ms = (after.tv_sec - now.tv_sec) * 1000 + (after.tv_nsec - now.tv_nsec) / 1000000;
    CHECK(waited_ms >= 20 && waited_ms < 300);

    // detach: a thread that is running, one that has ended, one made detached
    static std::atomic<int> stop, detached_done;
    auto waiter = [](void *) -> void * { while (!stop) usleep(1000); detached_done++; return nullptr; };
    auto quick = [](void *) -> void * { detached_done++; return nullptr; };
    pthread_t running, ended, born;
    pthread_attr_t pattr;
    int state = -1;
    size_t stack = 0;
    pthread_create(&running, nullptr, waiter, nullptr);
    pthread_create(&ended, nullptr, quick, nullptr);
    usleep(5000);                                       // `ended` is a zombie by now
    CHECK(pthread_detach(running) == 0 && pthread_detach(ended) == 0);
    CHECK(pthread_join(ended, nullptr) == ESRCH && pthread_detach(running) == EINVAL);
    pthread_attr_init(&pattr);
    CHECK(pthread_attr_setdetachstate(&pattr, PTHREAD_CREATE_DETACHED) == 0 &&
          pthread_attr_getdetachstate(&pattr, &state) == 0 && state == PTHREAD_CREATE_DETACHED &&
          pthread_attr_setstacksize(&pattr, 128 * 1024) == 0 && pthread_attr_getstacksize(&pattr, &stack) == 0 &&
          stack == 128 * 1024);
    CHECK(pthread_create(&born, &pattr, quick, nullptr) == 0);
    stop = 1;
    for (int i = 0; i < 200 && detached_done < 3; i++)
        usleep(1000);
    CHECK(detached_done == 3 && pthread_join(running, nullptr) == ESRCH);

    div_t d = div(-17, 5);
    lldiv_t ld = lldiv(1000000000000LL, 7);
    char text[40];
    CHECK(d.quot == -3 && d.rem == -2 && ld.rem == 1000000000000LL % 7 && llabs(-5LL) == 5 &&
          strerror_r(ENOENT, text, sizeof(text)) == 0 && strstr(text, "No such") && strerror_r(ENOENT, text, 4) == ERANGE &&
          sysconf(_SC_NPROCESSORS_ONLN) >= 1 && sysconf(_SC_PAGESIZE) == 4096);
    part("C library additions", "pthread_once, keys, recursive mutex, clockwait, detach, attributes");
}

// ---- no exceptions ------------------------------------------------------------------

// The child: started by t_no_exceptions() below, or with "run cxxtest --throw".
static int throw_something()
{
    MsgSendPulse(note, 10, 1, 0);                       // 1: started
    std::vector<int> v(3);
    printf("cxxtest: asking for element 10 of 3; the program should end here\n");
    volatile size_t index = 10;
    int value = v.at(index);                            // would throw std::out_of_range
    MsgSendPulse(note, 10, 4, 0);                       // 4: still here, which is wrong
    printf("cxxtest: vector::at() returned %d\n", value);
    return 0;
}

static void t_no_exceptions()
{
    // Run ourselves again to do what must not be survived, and watch: the
    // child reports on our channel, and so does the kernel when it ends.
    int chid = ChannelCreate(0), coid = ConnectAttach(0, 0, chid, 0, 0);
    int pid = nsk_run("/proc/boot/cxxtest --throw", 0, coid);
    bool started = false, survived = false, ended = false;
    CHECK(pid > 0);
    if (pid > 0) {
        nsk_debug(NSK_DBG_ATTACH, pid, coid, 0, 0);     // for the pulse when it exits
        for (int i = 0; i < 100 && !ended; i++) {       // at most a second
            uint64_t wait = 10 * 1000 * 1000;
            TimerTimeout(CLOCK_MONOTONIC, _NTO_TIMEOUT_RECEIVE, nullptr, &wait, nullptr);
            struct _pulse pulse;
            if (MsgReceive(chid, &pulse, sizeof(pulse), nullptr) != 0)
                continue;
            started = started || pulse.code == 1;
            survived = survived || pulse.code == 4;
            ended = ended || (pulse.code == NSK_PULSE_EXITED && pulse.value.sival_int == pid);
        }
    }
    ChannelDestroy(chid);
    CHECK(started && ended && !survived);
#if defined(__cpp_exceptions) || defined(__cpp_rtti)
    CHECK(!"built with exceptions or RTTI");
#endif
    part("no exceptions", "vector::at() out of range ended the child with abort(), not a throw");
}

int main()
{
    note = static_cast<int>(__nsk_arg[1]);
    char line[128];
    if (nsk_cmdline(line, sizeof(line)) >= 0 && strstr(line, "--throw"))
        _Exit(throw_something());                       // no verdict from this one
    MsgSendPulse(note, 10, 1, 0);
    last = ClockTime();
    t_globals();
    t_new();
    t_static_local();
    t_thread_local();
    t_containers();
    t_strings();
    t_utilities();
    t_threads();
    t_pthread();
    t_no_exceptions();
    return 0;                                           // and then the destructors: see verdict()
}
