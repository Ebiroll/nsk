// A small shared library for testing user/solib with libstdc++ and libgcc_s
// loaded (rknn_load runs it when it is next to them; built only with
// RKNN_TEST=1, see rknn.mk): C++ exceptions thrown and caught inside loaded
// code, destructors run while unwinding, and a thread-local variable with an
// initial value. No headers: what it uses of libstdc++ is declared here.
namespace std {
class exception {
public:
    virtual ~exception() noexcept;
    virtual const char *what() const noexcept;
};
void __throw_out_of_range(const char *) __attribute__((noreturn));
}

#define NOINLINE __attribute__((noinline))

static NOINLINE void thrower(int v)
{
    throw v;
}

extern "C" int ehtest_catch_int(int v)
{
    try {
        thrower(v);
    } catch (int e) {
        return e + 1;
    }
    return -1;
}

// what vector::at() does when the index is out of range
extern "C" int ehtest_catch_std(int v)
{
    try {
        std::__throw_out_of_range("hello ehtest");
    } catch (std::exception &e) {
        int n = 0;
        while (e.what()[n])
            n++;
        return v + n;
    }
    return -1;
}

struct Guard {
    int *count;
    ~Guard() { *count += 4; }
};

static NOINLINE void deep(int n, int *count)
{
    Guard g{count};
    if (n <= 1)
        throw 3L;
    deep(n - 1, count);
    *count += 1000;                     // not reached
}

extern "C" int ehtest_unwind(int n)
{
    int count = 0;
    try {
        deep(n, &count);
    } catch (long v) {
        return count + (int)v;
    }
    return -1;
}

static thread_local int counter = 1000;

extern "C" NOINLINE int ehtest_tls(int add)
{
    counter += add;
    return counter;
}
