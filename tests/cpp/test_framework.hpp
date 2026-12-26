#pragma once
// Tiny self-contained test framework (no third-party dependency).
//
//   TEST(name) { CHECK(cond); CHECK_EQ(a, b); CHECK_NEAR(a, b, tol); REQUIRE(cond); }
//
// Run all tests: ./test_x            Run a subset: ./test_x <substring>

#include <cmath>
#include <cstdio>
#include <functional>
#include <sstream>
#include <string>
#include <vector>

namespace sf_test {

struct TestCase {
    const char* name;
    std::function<void()> fn;
};

inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> tests;
    return tests;
}

struct Registrar {
    Registrar(const char* name, std::function<void()> fn) { registry().push_back({name, std::move(fn)}); }
};

struct RequireFailure {};

inline int& failures() {
    static int f = 0;
    return f;
}

inline void report(const char* file, int line, const std::string& msg) {
    ++failures();
    std::fprintf(stderr, "  FAILED %s:%d: %s\n", file, line, msg.c_str());
}

template <typename T>
std::string to_str(const T& v) {
    std::ostringstream ss;
    ss << v;
    return ss.str();
}

inline int run_all(int argc, char** argv) {
    const std::string filter = argc > 1 ? argv[1] : "";
    int ran = 0, failed_tests = 0;
    for (const auto& t : registry()) {
        if (!filter.empty() && std::string(t.name).find(filter) == std::string::npos) continue;
        ++ran;
        const int before = failures();
        try {
            t.fn();
        } catch (const RequireFailure&) {
        } catch (const std::exception& e) {
            report(__FILE__, __LINE__, std::string("unexpected exception: ") + e.what());
        }
        const bool ok = failures() == before;
        if (!ok) ++failed_tests;
        std::fprintf(stderr, "[%s] %s\n", ok ? " OK " : "FAIL", t.name);
    }
    std::fprintf(stderr, "%d test(s), %d failed\n", ran, failed_tests);
    return (failed_tests == 0 && ran > 0) ? 0 : 1;
}

}  // namespace sf_test

#define SF_CAT2(a, b) a##b
#define SF_CAT(a, b) SF_CAT2(a, b)

#define TEST(name)                                                                    \
    static void SF_CAT(test_fn_, name)();                                             \
    static const sf_test::Registrar SF_CAT(test_reg_, name)(#name, SF_CAT(test_fn_, name)); \
    static void SF_CAT(test_fn_, name)()

#define CHECK(cond)                                                       \
    do {                                                                  \
        if (!(cond)) sf_test::report(__FILE__, __LINE__, "CHECK(" #cond ")"); \
    } while (0)

#define REQUIRE(cond)                                                          \
    do {                                                                       \
        if (!(cond)) {                                                         \
            sf_test::report(__FILE__, __LINE__, "REQUIRE(" #cond ")");         \
            throw sf_test::RequireFailure{};                                   \
        }                                                                      \
    } while (0)

#define CHECK_EQ(a, b)                                                                                     \
    do {                                                                                                   \
        const auto& sf_a = (a);                                                                            \
        const auto& sf_b = (b);                                                                            \
        if (!(sf_a == sf_b))                                                                               \
            sf_test::report(__FILE__, __LINE__,                                                            \
                            "CHECK_EQ(" #a ", " #b "): " + sf_test::to_str(sf_a) + " != " + sf_test::to_str(sf_b)); \
    } while (0)

#define CHECK_NEAR(a, b, tol)                                                                              \
    do {                                                                                                   \
        const double sf_a = static_cast<double>(a);                                                        \
        const double sf_b = static_cast<double>(b);                                                        \
        if (!(std::fabs(sf_a - sf_b) <= (tol)))                                                            \
            sf_test::report(__FILE__, __LINE__, "CHECK_NEAR(" #a ", " #b "): " + sf_test::to_str(sf_a) +   \
                                                    " vs " + sf_test::to_str(sf_b));                       \
    } while (0)

#define SF_TEST_MAIN() \
    int main(int argc, char** argv) { return sf_test::run_all(argc, argv); }
