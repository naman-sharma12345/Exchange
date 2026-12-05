#pragma once
#include <cstdio>
// Minimal test harness (no third-party dependency).
//
//   KX_TEST(name) { CHECK(x); CHECK_EQ(a, b); REQUIRE(ptr != nullptr); CHECK_THROWS_AS(f(), E); }
//
// CHECK* records a failure and continues; REQUIRE* stops the current test.
// Tests can also run code in a separate process:
//   KX_CHILD(role) { ...; return exit_code; }   // runs when the binary gets: --child role args...
//   kx::test::spawn_child("role", {args}, job)  // from a test
// Run with a substring filter:  test_platform.exe section

#include <concepts>
#include <cstdint>
#include <functional>
#include <ostream>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace kx::test {

struct TestCase {
    std::string_view name;
    std::string_view file;
    int line;
    void (*fn)();
};

using ChildFn = int (*)(const std::vector<std::string>& args);

struct ChildEntry {
    std::string_view role;
    ChildFn fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

inline std::vector<ChildEntry>& child_registry() {
    static std::vector<ChildEntry> children;
    return children;
}

struct Registrar {
    Registrar(std::string_view name, std::string_view file, int line, void (*fn)()) {
        registry().push_back({name, file, line, fn});
    }
};

struct ChildRegistrar {
    ChildRegistrar(std::string_view role, ChildFn fn) { child_registry().push_back({role, fn}); }
};

// Thrown by REQUIRE to abort the current test only.
struct RequireFailed {};

// Defined in kx_test_main.cpp.
void record_failure(std::string_view file, int line, std::string_view message);

// Prints an informational line under the running test (measurements, counts).
inline void describe_note(const std::string& text) { std::printf("       - %s\n", text.c_str()); }

template <class T>
std::string describe(const T& value) {
    if constexpr (std::is_same_v<T, bool>) {
        return value ? "true" : "false";
    } else if constexpr (std::is_enum_v<T>) {
        return std::to_string(static_cast<long long>(static_cast<std::underlying_type_t<T>>(value)));
    } else if constexpr (std::is_same_v<T, std::wstring> || std::is_same_v<T, std::wstring_view>) {
        return "<wide string>";
    } else if constexpr (requires(std::ostream& os, const T& v) { os << v; }) {
        std::ostringstream os;
        if constexpr (std::is_same_v<T, std::string> || std::is_same_v<T, std::string_view> ||
                      std::is_same_v<std::decay_t<T>, const char*>) {
            os << '"' << value << '"';
        } else if constexpr (std::is_integral_v<T> && sizeof(T) == 1) {
            os << static_cast<int>(value);
        } else {
            os << value;
        }
        return os.str();
    } else {
        return "<unprintable>";
    }
}

template <class A, class B>
bool check_eq(const A& a, const B& b, std::string_view expr_a, std::string_view expr_b, std::string_view file,
              int line) {
    bool equal = false;
    if constexpr (std::is_integral_v<A> && std::is_integral_v<B> && !std::is_same_v<A, bool> &&
                  !std::is_same_v<B, bool>) {
        equal = std::cmp_equal(a, b);  // no signed/unsigned surprises
    } else {
        equal = (a == b);
    }
    if (!equal) {
        std::string msg = "CHECK_EQ(" + std::string(expr_a) + ", " + std::string(expr_b) + ")\n      left:  " +
                          describe(a) + "\n      right: " + describe(b);
        record_failure(file, line, msg);
    }
    return equal;
}

}  // namespace kx::test

#define KX_TEST_CONCAT_(a, b) a##b
#define KX_TEST_CONCAT(a, b) KX_TEST_CONCAT_(a, b)

#define KX_TEST(name)                                                                              \
    static void KX_TEST_CONCAT(kx_test_fn_, name)();                                              \
    static const ::kx::test::Registrar KX_TEST_CONCAT(kx_test_reg_, name){                        \
        #name, __FILE__, __LINE__, &KX_TEST_CONCAT(kx_test_fn_, name)};                           \
    static void KX_TEST_CONCAT(kx_test_fn_, name)()

#define KX_CHILD(role)                                                                             \
    static int KX_TEST_CONCAT(kx_child_fn_, role)(const std::vector<std::string>& args);         \
    static const ::kx::test::ChildRegistrar KX_TEST_CONCAT(kx_child_reg_, role){                  \
        #role, &KX_TEST_CONCAT(kx_child_fn_, role)};                                              \
    static int KX_TEST_CONCAT(kx_child_fn_, role)([[maybe_unused]] const std::vector<std::string>& args)

#define CHECK(expr)                                                              \
    do {                                                                         \
        if (!(expr)) {                                                           \
            ::kx::test::record_failure(__FILE__, __LINE__, "CHECK(" #expr ")"); \
        }                                                                        \
    } while (0)

#define REQUIRE(expr)                                                              \
    do {                                                                           \
        if (!(expr)) {                                                             \
            ::kx::test::record_failure(__FILE__, __LINE__, "REQUIRE(" #expr ")"); \
            throw ::kx::test::RequireFailed{};                                     \
        }                                                                          \
    } while (0)

#define CHECK_EQ(a, b) (void)::kx::test::check_eq((a), (b), #a, #b, __FILE__, __LINE__)

#define REQUIRE_EQ(a, b)                                                     \
    do {                                                                     \
        if (!::kx::test::check_eq((a), (b), #a, #b, __FILE__, __LINE__)) {  \
            throw ::kx::test::RequireFailed{};                               \
        }                                                                    \
    } while (0)

#define CHECK_THROWS_AS(expr, Exception)                                                             \
    do {                                                                                             \
        bool kx_thrown_ = false;                                                                     \
        try {                                                                                        \
            (void)(expr);                                                                            \
        } catch (const Exception&) {                                                                 \
            kx_thrown_ = true;                                                                       \
        } catch (...) {                                                                              \
            ::kx::test::record_failure(__FILE__, __LINE__, "CHECK_THROWS_AS(" #expr ", " #Exception \
                                                           "): threw a different exception");        \
            kx_thrown_ = true;                                                                       \
        }                                                                                            \
        if (!kx_thrown_) {                                                                           \
            ::kx::test::record_failure(__FILE__, __LINE__,                                           \
                                       "CHECK_THROWS_AS(" #expr ", " #Exception "): nothing thrown");\
        }                                                                                            \
    } while (0)

#define CHECK_NOTHROW(expr)                                                                       \
    do {                                                                                          \
        try {                                                                                     \
            (void)(expr);                                                                         \
        } catch (const std::exception& kx_e_) {                                                   \
            ::kx::test::record_failure(__FILE__, __LINE__,                                        \
                                       std::string("CHECK_NOTHROW(" #expr "): ") + kx_e_.what()); \
        } catch (...) {                                                                           \
            ::kx::test::record_failure(__FILE__, __LINE__, "CHECK_NOTHROW(" #expr "): threw");   \
        }                                                                                         \
    } while (0)
