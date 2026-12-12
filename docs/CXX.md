# C++ and the math library on NSK

NSK programs can be written in C++17. The compiler is clang++ 18, the library is LLVM's libc++ 18.1.8 with libc++abi, built from their sources for NSK. Exceptions and RTTI are off. This page says what works, what does not, how to build a program, and how the pieces work underneath. The math library (`<math.h>`) is described at the end; C programs can use it without C++.

The test for all of it is `user/cxxtest.cpp`. It runs at every boot as a self test, and from the shell with `run cxxtest`.

## Milestone checklist

### Works (each line is a part of `cxxtest`)

| Feature | What is tested |
|---|---|
| Global constructors and destructors | objects, a `std::vector` and a lambda initialised before `main()`; destructors in reverse order at `exit()`; `atexit()`; `.init_array` and `.fini_array` |
| `new` and `delete` | objects, arrays, `alignas(64)` and `alignas(4096)` types, `nothrow`, placement |
| Static locals | one construction when four threads ask at the same time |
| `thread_local` | a copy per thread, constructed on first use, destroyed when the thread ends; the main thread's at `exit()` |
| Containers and algorithms | `vector`, `array`, `map`, `unordered_map`, `set`, `deque`, `list`, `bitset`; `sort`, `find`, `accumulate` and friends |
| Strings | `string`, `string_view`, `to_string`, `stoi`, `stod`, `to_chars`, `from_chars` |
| Memory and utilities | `unique_ptr`, `shared_ptr`, `weak_ptr`, `optional`, `function`, `variant`, `any`, `tuple`, `<random>` engines, `<cmath>` |
| Threads | `std::thread`, `mutex`, `recursive_mutex`, `condition_variable` (also with a timeout), `atomic`, `call_once`, `shared_mutex`, `future` and `promise`, `this_thread::sleep_for`, `chrono` clocks |
| No exceptions | `vector::at()` out of range ends the program with `abort()` |

### Switched off

| What | Why |
|---|---|
| Exceptions (`-fno-exceptions`) | no unwinder is linked. `throw`, `try` and `catch` do not compile. Where the library would throw (`at()`, `stoi("x")`, `bad_alloc`, an empty `function`) it prints a line and calls `abort()` |
| RTTI (`-fno-rtti`) | no `dynamic_cast`, no `typeid`. `std::any` and `std::function` work without it |
| Streams and locales | `<iostream>`, `<fstream>`, `<sstream>`, `<locale>`, `<regex>`. Use `printf`. `<format>` has not been tried |
| Wide characters | `wchar_t` strings and `<cwchar>` |
| `<filesystem>` | the C library has no `stat` family complete enough yet |
| `std::random_device` | no entropy source in the C library. The engines (`mt19937` and the others) work |
| Time zones | `<chrono>` clocks and durations work, the zone database does not |
| `long double` math | `long double` is 128 bits on aarch64 and needs a soft-float library that is not here. See the math library below |

The link step checks this: a program that would pull in an unwinder or a `throw` is refused with a message.

### Next, roughly in order

1. **Exceptions.** Needs LLVM's libunwind, `.eh_frame` kept in the link, and `cxa_exception.cpp` and `cxa_personality.cpp` from libc++abi. The loader and the kernel need no change. Expect about 60 KiB more per program.
2. **RTTI.** A compiler switch once exceptions are in; libc++abi's part (`private_typeinfo.cpp`) is already built.
3. **iostream.** Needs locale support in the C library (`<locale.h>`, `<wchar.h>`, `mbrtowc` and friends), or libc++'s "no locale" configuration from a newer LLVM.
4. **filesystem.** Needs `stat`, `lstat`, `readlink`, `realpath`, `utimensat` in the C library first.
5. **locale.** Last; only the "C" locale is planned.

## Building a C++ program

libc++'s sources are not in this tree. Fetch them once (two tarballs from the LLVM 18.1.8 release, checked against a SHA-256, 12 MiB unpacked into `build/libcxx-18.1.8`):

```sh
make BOARD=virt WITH_CXX=1        # fetches, builds libc++.a and libc++abi.a, then everything else
```

After that a plain `make` builds C++ as well, because the sources are there. `make WITH_CXX=0` leaves C++ out. Without the sources nothing changes: the build is as before and the boot self test skips `cxxtest`.

Your own program:

```sh
# 1. write it: user/myprog.cpp, with int main() or int main(int, char **)
# 2. build just that program
make BOARD=virt build/virt/user/myprog
# 3. or put it in the image: add its name to CXX_PROGS in cxx.mk
nsk# run myprog
```

A program is one `.cpp` file. The flags are `CXXFLAGS` in `cxx.mk`: `-std=c++17 -fno-exceptions -fno-rtti -O2 -Wall -Wextra`. C headers from `user/include` and `include` can be used directly; they all carry `extern "C"`. The NSK calls (`MsgSend`, `nsk_run`, ...) are there as in C.

Two things to know:

- C++ programs use floating point registers freely (the compiler uses them for copying, too), so every thread gets an FP context on first use. That is the default lazy build. C++ has not been tried with `FP_STRICT=1` and is not expected to work there.
- A thread's stack is 64 KiB unless you ask for more, and a process can have 32 threads. `std::thread` has no way to set a stack size; use `pthread_create` with an attribute for a thread that needs more.

## How the runtime pieces work

**Start and end.** The linker script (`user/user.ld`) collects `.preinit_array`, `.init_array` and `.fini_array`. `user/lib/crt0.c` calls the first two before `main()`. `exit()` (`user/lib/atexit.c`) then runs, in this order: destructors of the main thread's `thread_local` objects, everything registered with `__cxa_atexit` and `atexit` in reverse order, `.fini_array` in reverse order. `_Exit()` and `abort()` skip all of that. Destructors of globals are registered by the compiler with `__cxa_atexit`; `__dso_handle` is in the C library.

**`new` and `delete`.** libc++abi's operators call `malloc` and `free`. The aligned forms call `aligned_alloc` (`user/lib/malloc.c`), which can align up to a page and more. When memory runs out, `new` calls the new-handler and then `abort()`.

**Static locals.** `__cxa_guard_acquire` and friends are libc++abi's own, on top of a pthread mutex and condition variable. Two threads that reach the same static at once: one constructs, the other waits.

**`thread_local`.** The kernel gives every thread a copy of the program's TLS image, as it does for C's `__thread`. An object with a constructor is built on first use in each thread. Its destructor is registered with `__cxa_thread_atexit`, which libc++abi passes to `__cxa_thread_atexit_impl` in the C library. The list is run when the thread returns from its function or calls `pthread_exit`. When one thread calls `exit()`, the other threads' objects are not destroyed (as on Linux).

**Threads.** libc++ uses the pthread API. For that the C library gained `pthread_once`, `pthread_key_create` and the other key calls (destructors run at thread end, up to four rounds), `pthread_detach`, recursive and error-checking mutexes, `pthread_cond_clockwait`, `pthread_mutex_clocklock`, condition variable attributes with a clock, and the attribute calls. A recursive mutex keeps its depth in the mutex's `__count` word in user space; the kernel sees an ordinary mutex. `pthread_detach` is the one new kernel call, `ThreadDetach(tid)`: the kernel frees a detached thread when it ends, or at once if it has ended already.

**Sleeping.** `nanosleep` (and so `sleep_for`) never returns early: it asks the kernel for one timer tick more than the rounded time, because the kernel counts whole 1 ms ticks from the current one.

**What would throw.** With `-fno-exceptions` libc++ calls `__libcpp_verbose_abort`, which prints the reason and calls `abort()`. `abort()` ends the process with status 134. On the console:

```
out_of_range was thrown in -fno-exceptions mode with message "vector"abort() in pid 26
```

## Sizes

Measured on `BOARD=virt3`, clang 18, `-O2`. "In the image" is the stripped file as packed into the IFS.

| Program | text | In the image |
|---|---|---|
| `hello` (C, integer only) | 53 KiB | 81 KiB |
| a C++ program printing a `vector<string>` | 33 KiB | 48 KiB |
| `mathtest` (C, 25 math functions, `printf("%f")`, `strtod`) | 147 KiB | 184 KiB |
| `cxxtest` (all of the above checklist) | 259 KiB | 327 KiB |

A small C++ program is smaller than a C one because the C++ link drops unused functions (`--gc-sections`) and the C link does not. The libraries on the build machine: `libc++.a` 2.7 MiB, `libc++abi.a` 0.5 MiB, `libm.a` 0.9 MiB, all with debug information; only what a program uses is linked.

## The math library

`<math.h>` and `<fenv.h>` come with `libm.a`, which is the math part of musl 1.2.5 (MIT licence; see `third_party/musl-math/COPYRIGHT` and `README.NSK` there).

- All `double` and `float` functions of C99: `sin`, `cos`, `tan`, their inverses and hyperbolic forms, `exp`, `exp2`, `expm1`, `log`, `log2`, `log10`, `log1p`, `pow`, `sqrt`, `cbrt`, `hypot`, `fmod`, `remainder`, `remquo`, `floor`, `ceil`, `round`, `trunc`, `rint`, `lrint`, `nearbyint`, `frexp`, `ldexp`, `modf`, `scalbn`, `ilogb`, `logb`, `copysign`, `nextafter`, `fdim`, `fmax`, `fmin`, `fma`, `erf`, `erfc`, `tgamma`, `lgamma`, the Bessel functions, and the `f` form of each. `sqrt`, `fabs`, `floor`, `ceil`, `fma` and some others are single instructions.
- No `long double` functions (`sinl` and so on), and `long double` arithmetic does not link.
- The functions do not set `errno`; they raise the floating point flags (`<fenv.h>`), as musl does.

A C program that wants it is listed in `FP_PROGS` in `cxx.mk` (C++ programs get it always). Such a program is compiled without `-mgeneral-regs-only` and linked with `libm.a` and with a second build of the C library that may use FP registers. Only that build has:

- `printf` with `%f %F %e %E %g %G %a %A`, correctly rounded at any precision;
- `strtod`, `strtof`, `atof`, correctly rounded.

Other programs are built as before; in them `%f` is not available.

`user/mathtest.c` is the test (`run mathtest`, and at every boot): exact cases, constants, 25 functions against a table of 515 values computed with glibc, and `strtod` and `printf` round trips. The worst error it sees is 2 ulp, in `cbrt`, and there musl is the one that is right.

A program can also load C++ libraries built for Linux (GNU libstdc++ with exceptions, as shared objects) at run time: see [RKNN.md](RKNN.md).
