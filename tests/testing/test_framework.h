#pragma once

#include <algorithm>
#include <chrono>
#include <cmath>
#include <concepts>
#include <cstddef>
#include <cstdint>
#include <cstdlib>
#include <exception>
#include <filesystem>
#include <iostream>
#include <mutex>
#include <optional>
#include <sstream>
#include <string>
#include <string_view>
#include <type_traits>
#include <utility>
#include <vector>

namespace testing {

class Message {
public:
    Message() = default;

    template <typename T>
    Message& operator<<(T const& value) {
        stream_ << value;
        return *this;
    }

    using StreamManip = std::ostream& (*)(std::ostream&);
    Message& operator<<(StreamManip manip) {
        manip(stream_);
        return *this;
    }

    [[nodiscard]] std::string GetString() const { return stream_.str(); }

private:
    std::ostringstream stream_;
};

class Test {
public:
    virtual ~Test() = default;

    static void SetUpTestSuite() {}
    static void TearDownTestSuite() {}

    [[nodiscard]] static bool HasFailure();
    [[nodiscard]] static bool HasFatalFailure();
    [[nodiscard]] static bool HasNonfatalFailure();

protected:
    Test() = default;
    virtual void SetUp() {}
    virtual void TearDown() {}
};

namespace internal {

using TestFn      = void (*)();
using SuiteHookFn = void (*)();

struct TestCase {
    std::string_view suite;
    std::string_view name;
    char const*      file{""};
    int              line{0};
    TestFn           fn{nullptr};
    SuiteHookFn      setUpSuite{nullptr};
    SuiteHookFn      tearDownSuite{nullptr};
};

struct TraceEntry {
    char const* file{""};
    int         line{0};
    std::string message;
};

struct TestFailure {
    std::string             file;
    int                     line{0};
    bool                    fatal{false};
    std::string             message;
    std::vector<TraceEntry> traces;
};

struct AssertionAbort final : std::exception {
    [[nodiscard]] char const* what() const noexcept override { return "Test assertion aborted"; }
};

struct TestSkipped final : std::exception {
    std::string file;
    int         line{0};
    std::string message;

    TestSkipped(char const* f, int l, std::string msg)
    : file(f ? std::string(f) : std::string{}),
      line(l),
      message(std::move(msg)) {}

    [[nodiscard]] char const* what() const noexcept override { return "Test skipped"; }
};

struct RuntimeOptions {
    std::string filter{"*"};
    bool        listTests{false};
    bool        brief{false};
};

[[nodiscard]] inline std::optional<std::string> getEnvVar(char const* name) {
#if defined(_MSC_VER)
    char*       raw = nullptr;
    std::size_t len = 0;
    if (_dupenv_s(&raw, &len, name) == 0 && raw != nullptr) {
        std::string value(raw);
        std::free(raw);
        return value;
    }
    if (raw != nullptr) {
        std::free(raw);
    }
    return std::nullopt;
#else
    if (char const* raw = std::getenv(name); raw != nullptr) {
        return std::string(raw);
    }
    return std::nullopt;
#endif
}

[[nodiscard]] inline RuntimeOptions& runtimeOptions() {
    static RuntimeOptions opts = [] {
        RuntimeOptions initial;
        if (auto env = getEnvVar("TEST_FILTER"); env.has_value()) {
            initial.filter = std::move(*env);
        }
        return initial;
    }();
    return opts;
}

[[nodiscard]] inline std::vector<TestCase>& registry() {
    static std::vector<TestCase> cases;
    return cases;
}

struct AutoRegistrar {
    AutoRegistrar(
        std::string_view suite,
        std::string_view name,
        char const*      file,
        int              line,
        TestFn           fn,
        SuiteHookFn      setUpSuite    = nullptr,
        SuiteHookFn      tearDownSuite = nullptr
    ) {
        registry().push_back(TestCase{suite, name, file, line, fn, setUpSuite, tearDownSuite});
    }
};

[[nodiscard]] inline std::mutex& failureMutex() {
    static std::mutex mtx;
    return mtx;
}

[[nodiscard]] inline std::vector<TestFailure>*& activeFailuresRef() noexcept {
    static std::vector<TestFailure>* current = nullptr;
    return current;
}

[[nodiscard]] inline std::vector<TraceEntry>& traceStack() noexcept {
    thread_local std::vector<TraceEntry> stack;
    return stack;
}

class ScopedTraceGuard {
public:
    ScopedTraceGuard(char const* file, int line, Message const& msg) {
        traceStack().push_back(TraceEntry{file ? file : "<unknown>", line, msg.GetString()});
    }

    ~ScopedTraceGuard() {
        auto& stack = traceStack();
        if (!stack.empty()) {
            stack.pop_back();
        }
    }

    ScopedTraceGuard(ScopedTraceGuard const&)            = delete;
    ScopedTraceGuard& operator=(ScopedTraceGuard const&) = delete;
};

inline void recordFailure(char const* file, int line, std::string message, bool fatal = false) {
    auto const&                 traces = traceStack();
    std::lock_guard<std::mutex> lock(failureMutex());
    if (auto* failures = activeFailuresRef()) {
        failures->push_back(
            TestFailure{file ? std::string(file) : std::string{}, line, fatal, std::move(message), traces}
        );
        return;
    }
    std::cerr << (file ? file : "<unknown>") << ':' << line << ": Failure\n" << message << '\n';
}

class NonFatalAssertHelper {
public:
    NonFatalAssertHelper(char const* file, int line, std::string message)
    : file_(file),
      line_(line),
      message_(std::move(message)) {}

    void operator=(Message const& extra) const {
        std::string full = message_;
        std::string tail = extra.GetString();
        if (!tail.empty()) {
            if (!full.empty()) {
                full.push_back('\n');
            }
            full.append(tail);
        }
        recordFailure(file_, line_, std::move(full), false);
    }

private:
    char const* file_;
    int         line_;
    std::string message_;
};

class FatalAssertHelper {
public:
    FatalAssertHelper(char const* file, int line, std::string message)
    : file_(file),
      line_(line),
      message_(std::move(message)) {}

    [[noreturn]] void operator=(Message const& extra) const {
        std::string full = message_;
        std::string tail = extra.GetString();
        if (!tail.empty()) {
            if (!full.empty()) {
                full.push_back('\n');
            }
            full.append(tail);
        }
        recordFailure(file_, line_, std::move(full), true);
        throw AssertionAbort{};
    }

private:
    char const* file_;
    int         line_;
    std::string message_;
};

class SkipHelper {
public:
    SkipHelper(char const* file, int line) : file_(file), line_(line) {}

    [[noreturn]] void operator=(Message const& message) const { throw TestSkipped{file_, line_, message.GetString()}; }

private:
    char const* file_;
    int         line_;
};

struct Voidify {
    void operator=(Message const&) const noexcept {}
};

struct AssertionResult {
    bool        success{false};
    std::string message;

    [[nodiscard]] explicit operator bool() const noexcept { return success; }
};

[[nodiscard]] inline AssertionResult AssertionSuccess() noexcept { return AssertionResult{true, {}}; }

[[nodiscard]] inline AssertionResult AssertionFailureWith(std::string message) noexcept {
    return AssertionResult{false, std::move(message)};
}

template <typename T>
concept OstreamFormattable = requires(std::ostream& os, T const& value) { os << value; };

template <typename T>
[[nodiscard]] inline std::string formatValue(T const& value) {
    using Decayed = std::decay_t<T>;
    if constexpr (std::is_same_v<Decayed, std::nullptr_t>) {
        return "nullptr";
    } else if constexpr (std::is_same_v<Decayed, bool>) {
        return value ? "true" : "false";
    } else if constexpr (std::is_same_v<T, char const*> || std::is_same_v<T, char*>) {
        if (value == nullptr) {
            return "nullptr";
        }
        return "\"" + std::string(value) + "\"";
    } else if constexpr (std::is_same_v<Decayed, char const*> || std::is_same_v<Decayed, char*>) {
        return "\"" + std::string(value) + "\"";
    } else if constexpr (std::is_same_v<Decayed, std::string> || std::is_same_v<Decayed, std::string_view>) {
        return "\"" + std::string(value) + "\"";
    } else if constexpr (std::is_same_v<Decayed, std::filesystem::path>) {
        return "\"" + value.string() + "\"";
    } else if constexpr (std::is_enum_v<Decayed>) {
        if constexpr (OstreamFormattable<Decayed>) {
            std::ostringstream oss;
            oss << value;
            return oss.str();
        } else {
            return std::to_string(static_cast<std::underlying_type_t<Decayed>>(value));
        }
    } else if constexpr (std::is_same_v<Decayed, char> || std::is_same_v<Decayed, signed char>
                         || std::is_same_v<Decayed, unsigned char>) {
        return std::to_string(static_cast<int>(value));
    } else if constexpr (std::is_arithmetic_v<Decayed>) {
        std::ostringstream oss;
        oss << value;
        return oss.str();
    } else if constexpr (std::is_pointer_v<Decayed>) {
        if (value == nullptr) {
            return "nullptr";
        }
        std::ostringstream oss;
        if constexpr (std::is_function_v<std::remove_pointer_t<Decayed>>) {
            oss << "0x" << std::hex << reinterpret_cast<std::uintptr_t>(value);
        } else {
            oss << static_cast<void const*>(value);
        }
        return oss.str();
    } else if constexpr (OstreamFormattable<Decayed>) {
        std::ostringstream oss;
        oss << value;
        return oss.str();
    } else {
        return "<unprintable>";
    }
}

template <typename A, typename B>
inline constexpr bool isSafeCmpInt =
    std::is_integral_v<A> && std::is_integral_v<B> && !std::is_same_v<A, bool> && !std::is_same_v<B, bool>
    && !std::is_same_v<A, char> && !std::is_same_v<B, char> && !std::is_same_v<A, wchar_t>
    && !std::is_same_v<B, wchar_t> && !std::is_same_v<A, char8_t> && !std::is_same_v<B, char8_t>
    && !std::is_same_v<A, char16_t> && !std::is_same_v<B, char16_t> && !std::is_same_v<A, char32_t>
    && !std::is_same_v<B, char32_t>;

template <typename A, typename B>
[[nodiscard]] inline bool compareEq(A const& a, B const& b) {
    if constexpr (isSafeCmpInt<std::decay_t<A>, std::decay_t<B>>) {
        return std::cmp_equal(a, b);
    } else {
        return a == b;
    }
}

template <typename A, typename B>
[[nodiscard]] inline bool compareNe(A const& a, B const& b) {
    if constexpr (isSafeCmpInt<std::decay_t<A>, std::decay_t<B>>) {
        return std::cmp_not_equal(a, b);
    } else {
        return a != b;
    }
}

template <typename A, typename B>
[[nodiscard]] inline bool compareLt(A const& a, B const& b) {
    if constexpr (isSafeCmpInt<std::decay_t<A>, std::decay_t<B>>) {
        return std::cmp_less(a, b);
    } else {
        return a < b;
    }
}

template <typename A, typename B>
[[nodiscard]] inline bool compareLe(A const& a, B const& b) {
    if constexpr (isSafeCmpInt<std::decay_t<A>, std::decay_t<B>>) {
        return std::cmp_less_equal(a, b);
    } else {
        return a <= b;
    }
}

template <typename A, typename B>
[[nodiscard]] inline bool compareGt(A const& a, B const& b) {
    if constexpr (isSafeCmpInt<std::decay_t<A>, std::decay_t<B>>) {
        return std::cmp_greater(a, b);
    } else {
        return a > b;
    }
}

template <typename A, typename B>
[[nodiscard]] inline bool compareGe(A const& a, B const& b) {
    if constexpr (isSafeCmpInt<std::decay_t<A>, std::decay_t<B>>) {
        return std::cmp_greater_equal(a, b);
    } else {
        return a >= b;
    }
}

[[nodiscard]] inline AssertionResult checkBool(char const* expr, bool actual, bool expected) {
    if (actual == expected) {
        return AssertionSuccess();
    }
    std::ostringstream oss;
    oss << "Value of: " << expr << "\n  Actual: " << (actual ? "true" : "false")
        << "\nExpected: " << (expected ? "true" : "false");
    return AssertionFailureWith(oss.str());
}

enum class BinaryOp { Eq, Ne, Lt, Le, Gt, Ge };

[[nodiscard]] inline char const* binaryOpSymbol(BinaryOp op) noexcept {
    switch (op) {
    case BinaryOp::Eq:
        return "==";
    case BinaryOp::Ne:
        return "!=";
    case BinaryOp::Lt:
        return "<";
    case BinaryOp::Le:
        return "<=";
    case BinaryOp::Gt:
        return ">";
    case BinaryOp::Ge:
        return ">=";
    }
    return "?";
}

template <BinaryOp Op, typename A, typename B>
[[nodiscard]] inline AssertionResult checkBinary(char const* lhsExpr, char const* rhsExpr, A const& lhs, B const& rhs) {
    bool ok = false;
    if constexpr (Op == BinaryOp::Eq) {
        ok = compareEq(lhs, rhs);
    } else if constexpr (Op == BinaryOp::Ne) {
        ok = compareNe(lhs, rhs);
    } else if constexpr (Op == BinaryOp::Lt) {
        ok = compareLt(lhs, rhs);
    } else if constexpr (Op == BinaryOp::Le) {
        ok = compareLe(lhs, rhs);
    } else if constexpr (Op == BinaryOp::Gt) {
        ok = compareGt(lhs, rhs);
    } else if constexpr (Op == BinaryOp::Ge) {
        ok = compareGe(lhs, rhs);
    }
    if (ok) {
        return AssertionSuccess();
    }
    std::ostringstream oss;
    oss << "Expected: (" << lhsExpr << ") " << binaryOpSymbol(Op) << " (" << rhsExpr << ")"
        << "\n  Actual:   " << formatValue(lhs) << "\n  Expected: " << formatValue(rhs);
    return AssertionFailureWith(oss.str());
}

template <typename A, typename B, typename E>
[[nodiscard]] inline AssertionResult checkNear(
    char const* actualExpr,
    char const* expectedExpr,
    char const* errExpr,
    A const&    actual,
    B const&    expected,
    E const&    absError
) {
    double const a    = static_cast<double>(actual);
    double const b    = static_cast<double>(expected);
    double const tol  = static_cast<double>(absError);
    double const diff = std::abs(a - b);
    if (std::isfinite(diff) && std::isfinite(tol) && diff <= tol) {
        return AssertionSuccess();
    }
    std::ostringstream oss;
    oss << "The difference between " << actualExpr << " and " << expectedExpr << " is " << diff << ", which exceeds "
        << errExpr << " (" << tol << "), where"
        << "\n  " << actualExpr << " evaluates to " << a << ",\n  " << expectedExpr << " evaluates to " << b << '.';
    return AssertionFailureWith(oss.str());
}

template <typename A, typename B>
[[nodiscard]] inline AssertionResult
checkFloatEq(char const* actualExpr, char const* expectedExpr, A const& actual, B const& expected, double relTol) {
    double const a    = static_cast<double>(actual);
    double const b    = static_cast<double>(expected);
    double const diff = std::abs(a - b);
    double const tol  = relTol * std::max(1.0, std::max(std::abs(a), std::abs(b)));
    if (std::isfinite(diff) && diff <= tol) {
        return AssertionSuccess();
    }
    std::ostringstream oss;
    oss << "Expected equality of these values:"
        << "\n  " << actualExpr << "\n    Which is: " << a << "\n  " << expectedExpr << "\n    Which is: " << b
        << "\n    Tolerance: " << tol << ", Diff: " << diff;
    return AssertionFailureWith(oss.str());
}

template <typename T>
[[nodiscard]] inline std::optional<std::string_view> toOptionalStringView(T const& value) noexcept {
    using Decayed = std::decay_t<T>;
    if constexpr (std::is_same_v<Decayed, std::nullptr_t>) {
        return std::nullopt;
    } else if constexpr (std::is_same_v<T, char const*> || std::is_same_v<T, char*>) {
        return value == nullptr ? std::nullopt : std::optional<std::string_view>(std::string_view(value));
    } else if constexpr (std::is_same_v<Decayed, char const*> || std::is_same_v<Decayed, char*>) {
        return std::string_view(value);
    } else {
        return std::string_view(value);
    }
}

[[nodiscard]] inline std::string formatOptionalString(std::optional<std::string_view> const& value) {
    if (!value.has_value()) {
        return "nullptr";
    }
    return "\"" + std::string(*value) + "\"";
}

template <typename A, typename B>
[[nodiscard]] inline AssertionResult
checkStrCmp(char const* actualExpr, char const* expectedExpr, A const& actual, B const& expected, bool expectEqual) {
    auto const lhs = toOptionalStringView(actual);
    auto const rhs = toOptionalStringView(expected);
    bool const eq  = (lhs == rhs);
    if (eq == expectEqual) {
        return AssertionSuccess();
    }
    std::ostringstream oss;
    if (expectEqual) {
        oss << "Expected equality of these strings:"
            << "\n  " << actualExpr << "\n    Which is: " << formatOptionalString(lhs) << "\n  " << expectedExpr
            << "\n    Which is: " << formatOptionalString(rhs);
    } else {
        oss << "Expected: (" << actualExpr << ") != (" << expectedExpr << "), actual: " << formatOptionalString(lhs)
            << " vs " << formatOptionalString(rhs);
    }
    return AssertionFailureWith(oss.str());
}

template <typename H, typename N>
[[nodiscard]] inline AssertionResult
checkContains(char const* haystackExpr, char const* needleExpr, H const& haystack, N const& needle) {
    auto const h = toOptionalStringView(haystack);
    auto const n = toOptionalStringView(needle);
    if (h.has_value() && n.has_value() && h->find(*n) != std::string_view::npos) {
        return AssertionSuccess();
    }
    std::ostringstream oss;
    oss << "Expected (" << haystackExpr << ") to contain (" << needleExpr << ")"
        << "\n  Haystack: " << formatOptionalString(h) << "\n  Needle:   " << formatOptionalString(n);
    return AssertionFailureWith(oss.str());
}

[[nodiscard]] inline bool matchesGlob(std::string_view pattern, std::string_view text) noexcept {
    std::size_t pIdx      = 0;
    std::size_t tIdx      = 0;
    std::size_t starIdx   = std::string_view::npos;
    std::size_t matchTIdx = 0;

    while (tIdx < text.size()) {
        if (pIdx < pattern.size() && (pattern[pIdx] == '?' || pattern[pIdx] == text[tIdx])) {
            ++pIdx;
            ++tIdx;
        } else if (pIdx < pattern.size() && pattern[pIdx] == '*') {
            starIdx   = pIdx++;
            matchTIdx = tIdx;
        } else if (starIdx != std::string_view::npos) {
            pIdx = starIdx + 1;
            tIdx = ++matchTIdx;
        } else {
            return false;
        }
    }
    while (pIdx < pattern.size() && pattern[pIdx] == '*') {
        ++pIdx;
    }
    return pIdx == pattern.size();
}

[[nodiscard]] inline bool matchesColonPatternList(std::string_view list, std::string_view text) noexcept {
    std::size_t start = 0;
    while (true) {
        auto const       colon = list.find(':', start);
        std::string_view pattern =
            (colon == std::string_view::npos) ? list.substr(start) : list.substr(start, colon - start);
        if (matchesGlob(pattern, text)) {
            return true;
        }
        if (colon == std::string_view::npos) {
            break;
        }
        start = colon + 1;
    }
    return false;
}

[[nodiscard]] inline bool matchesFilter(std::string_view filter, std::string_view fullName) noexcept {
    auto const       dash = filter.find('-');
    std::string_view positive;
    std::string_view negative;
    if (dash == std::string_view::npos) {
        positive = filter;
    } else {
        positive = filter.substr(0, dash);
        negative = filter.substr(dash + 1);
        if (positive.empty()) {
            positive = "*";
        }
    }

    if (!matchesColonPatternList(positive, fullName)) {
        return false;
    }
    if (!negative.empty() && matchesColonPatternList(negative, fullName)) {
        return false;
    }
    return true;
}

} // namespace internal

inline bool Test::HasFailure() {
    std::lock_guard<std::mutex> lock(internal::failureMutex());
    auto const* const           failures = internal::activeFailuresRef();
    return failures != nullptr && !failures->empty();
}

inline bool Test::HasFatalFailure() {
    std::lock_guard<std::mutex> lock(internal::failureMutex());
    auto const* const           failures = internal::activeFailuresRef();
    if (failures == nullptr) {
        return false;
    }
    return std::any_of(failures->begin(), failures->end(), [](internal::TestFailure const& f) { return f.fatal; });
}

inline bool Test::HasNonfatalFailure() {
    std::lock_guard<std::mutex> lock(internal::failureMutex());
    auto const* const           failures = internal::activeFailuresRef();
    if (failures == nullptr) {
        return false;
    }
    return std::any_of(failures->begin(), failures->end(), [](internal::TestFailure const& f) { return !f.fatal; });
}

inline void InitTests(int* argc, char** argv) {
    auto& opts     = internal::runtimeOptions();
    opts.listTests = false;
    opts.brief     = false;
    if (auto env = internal::getEnvVar("TEST_FILTER"); env.has_value()) {
        opts.filter = std::move(*env);
    } else {
        opts.filter = "*";
    }

    if (argc == nullptr || argv == nullptr || *argc <= 0) {
        return;
    }

    int writeIdx = 1;
    for (int i = 1; i < *argc; ++i) {
        std::string_view const arg = argv[i] ? std::string_view(argv[i]) : std::string_view{};
        if (arg == "--list" || arg == "--list=1" || arg == "--list=true") {
            opts.listTests = true;
            continue;
        }
        if (arg == "--list=0" || arg == "--list=false") {
            opts.listTests = false;
            continue;
        }
        if (arg == "--brief" || arg == "--brief=1" || arg == "--brief=true") {
            opts.brief = true;
            continue;
        }
        if (arg == "--brief=0" || arg == "--brief=false") {
            opts.brief = false;
            continue;
        }
        if (arg.starts_with("--filter=")) {
            opts.filter = std::string(arg.substr(9));
            continue;
        }
        if (arg == "--filter" && i + 1 < *argc && argv[i + 1] != nullptr) {
            opts.filter = argv[++i];
            continue;
        }
        argv[writeIdx++] = argv[i];
    }
    argv[writeIdx] = nullptr;
    *argc          = writeIdx;
}

[[nodiscard]] inline int RunAllTests() {
    auto const& opts = internal::runtimeOptions();

    std::vector<internal::TestCase> cases = internal::registry();
    std::stable_sort(cases.begin(), cases.end(), [](internal::TestCase const& a, internal::TestCase const& b) {
        if (a.suite != b.suite) {
            return a.suite < b.suite;
        }
        return a.name < b.name;
    });

    struct SuiteGroup {
        std::string_view                suiteName;
        std::vector<internal::TestCase> tests;
    };

    std::vector<SuiteGroup> suites;
    std::size_t             selectedCount = 0;
    for (auto const& tc : cases) {
        std::string const fullName = std::string(tc.suite) + "." + std::string(tc.name);
        if (!internal::matchesFilter(opts.filter, fullName)) {
            continue;
        }
        if (suites.empty() || suites.back().suiteName != tc.suite) {
            suites.push_back(SuiteGroup{tc.suite, {}});
        }
        suites.back().tests.push_back(tc);
        ++selectedCount;
    }

    if (opts.listTests) {
        for (auto const& group : suites) {
            std::cout << group.suiteName << ".\n";
            for (auto const& tc : group.tests) {
                std::cout << "  " << tc.name << '\n';
            }
        }
        std::cout.flush();
        return 0;
    }

    auto const pluralTest  = [](std::size_t count) noexcept -> char const* { return count == 1 ? "test" : "tests"; };
    auto const pluralSuite = [](std::size_t count) noexcept -> char const* {
        return count == 1 ? "test suite" : "test suites";
    };

    std::cout << "[==========] Running " << selectedCount << ' ' << pluralTest(selectedCount) << " from "
              << suites.size() << ' ' << pluralSuite(suites.size()) << ".\n";
    std::cout << "[----------] Global test environment set-up.\n";

    std::size_t              passedCount  = 0;
    std::size_t              skippedCount = 0;
    std::size_t              failedCount  = 0;
    std::vector<std::string> failedNames;
    auto const               runStart = std::chrono::steady_clock::now();

    for (auto const& group : suites) {
        std::cout << "[----------] " << group.tests.size() << ' ' << pluralTest(group.tests.size()) << " from "
                  << group.suiteName << '\n';

        auto const suiteStart = std::chrono::steady_clock::now();
        if (!group.tests.empty() && group.tests.front().setUpSuite != nullptr) {
            group.tests.front().setUpSuite();
        }

        for (auto const& tc : group.tests) {
            std::string const fullName = std::string(tc.suite) + "." + std::string(tc.name);
            if (!opts.brief) {
                std::cout << "[ RUN      ] " << fullName << '\n';
            }

            std::vector<internal::TestFailure> failures;
            internal::TestFailure*             prevFailuresPtr = nullptr;
            {
                std::lock_guard<std::mutex> lock(internal::failureMutex());
                if (internal::activeFailuresRef() != nullptr && !internal::activeFailuresRef()->empty()) {
                    prevFailuresPtr = internal::activeFailuresRef()->data();
                }
                internal::activeFailuresRef() = &failures;
            }
            (void)prevFailuresPtr;
            internal::traceStack().clear();

            bool        skipped = false;
            std::string skipMessage;
            std::string skipFile;
            int         skipLine = 0;

            auto const testStart = std::chrono::steady_clock::now();
            try {
                if (tc.fn != nullptr) {
                    tc.fn();
                }
            } catch (internal::AssertionAbort const&) {
            } catch (internal::TestSkipped const& skip) {
                skipped     = true;
                skipFile    = skip.file;
                skipLine    = skip.line;
                skipMessage = skip.message;
            } catch (std::exception const& ex) {
                internal::recordFailure(tc.file, tc.line, std::string("Unhandled std::exception: ") + ex.what(), true);
            } catch (...) {
                internal::recordFailure(tc.file, tc.line, "Unhandled unknown exception", true);
            }
            auto const testEnd = std::chrono::steady_clock::now();

            internal::traceStack().clear();
            {
                std::lock_guard<std::mutex> lock(internal::failureMutex());
                internal::activeFailuresRef() = nullptr;
            }

            auto const elapsedMs = std::chrono::duration_cast<std::chrono::milliseconds>(testEnd - testStart).count();

            if (!failures.empty()) {
                ++failedCount;
                failedNames.push_back(fullName);
                for (auto const& f : failures) {
                    std::cout << f.file << ':' << f.line << ": Failure\n" << f.message << '\n';
                    if (!f.traces.empty()) {
                        std::cout << "Test trace:\n";
                        for (auto it = f.traces.rbegin(); it != f.traces.rend(); ++it) {
                            std::cout << it->file << ':' << it->line << ": " << it->message << '\n';
                        }
                    }
                }
                std::cout << "[  FAILED  ] " << fullName << " (" << elapsedMs << " ms)\n";
            } else if (skipped) {
                ++skippedCount;
                if (!opts.brief) {
                    if (!skipMessage.empty()) {
                        std::cout << skipFile << ':' << skipLine << ": Skipped\n" << skipMessage << '\n';
                    }
                    std::cout << "[  SKIPPED ] " << fullName << " (" << elapsedMs << " ms)\n";
                }
            } else {
                ++passedCount;
                if (!opts.brief) {
                    std::cout << "[       OK ] " << fullName << " (" << elapsedMs << " ms)\n";
                }
            }
        }

        if (!group.tests.empty() && group.tests.front().tearDownSuite != nullptr) {
            group.tests.front().tearDownSuite();
        }

        auto const suiteMs =
            std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - suiteStart)
                .count();
        std::cout << "[----------] " << group.tests.size() << ' ' << pluralTest(group.tests.size()) << " from "
                  << group.suiteName << " (" << suiteMs << " ms total)\n\n";
    }

    auto const totalMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(std::chrono::steady_clock::now() - runStart).count();

    std::cout << "[----------] Global test environment tear-down\n";
    std::cout << "[==========] " << selectedCount << ' ' << pluralTest(selectedCount) << " from " << suites.size()
              << ' ' << pluralSuite(suites.size()) << " ran. (" << totalMs << " ms total)\n";
    std::cout << "[  PASSED  ] " << passedCount << ' ' << pluralTest(passedCount) << ".\n";
    if (skippedCount > 0) {
        std::cout << "[  SKIPPED ] " << skippedCount << ' ' << pluralTest(skippedCount) << ".\n";
    }
    if (failedCount > 0) {
        std::cout << "[  FAILED  ] " << failedCount << ' ' << pluralTest(failedCount) << ", listed below:\n";
        for (auto const& name : failedNames) {
            std::cout << "[  FAILED  ] " << name << '\n';
        }
        std::cout << "\n " << failedCount << " FAILED " << (failedCount == 1 ? "TEST" : "TESTS") << '\n';
        std::cout.flush();
        return 1;
    }
    std::cout.flush();
    return 0;
}

} // namespace testing

#define PB_TEST_CONCAT_IMPL_(a, b)       a##b
#define PB_TEST_CONCAT_(a, b)            PB_TEST_CONCAT_IMPL_(a, b)
#define PB_TEST_CLASS_NAME_(suite, name) PB_TEST_CONCAT_(suite, PB_TEST_CONCAT_(_, PB_TEST_CONCAT_(name, _Test)))

#define TEST(TestSuiteName, TestName)                                                                                  \
    namespace {                                                                                                        \
    class PB_TEST_CLASS_NAME_(TestSuiteName, TestName) final : public ::testing::Test {                                \
    public:                                                                                                            \
        PB_TEST_CLASS_NAME_(TestSuiteName, TestName)() = default;                                                      \
        void TestBody();                                                                                               \
    };                                                                                                                 \
    void PB_TEST_CONCAT_(pb_test_entry_, PB_TEST_CLASS_NAME_(TestSuiteName, TestName))() {                             \
        PB_TEST_CLASS_NAME_(TestSuiteName, TestName) instance;                                                         \
        instance.TestBody();                                                                                           \
    }                                                                                                                  \
    ::testing::internal::AutoRegistrar PB_TEST_CONCAT_(pb_test_reg_, PB_TEST_CLASS_NAME_(TestSuiteName, TestName))(    \
        #TestSuiteName,                                                                                                \
        #TestName,                                                                                                     \
        __FILE__,                                                                                                      \
        __LINE__,                                                                                                      \
        &PB_TEST_CONCAT_(pb_test_entry_, PB_TEST_CLASS_NAME_(TestSuiteName, TestName)),                                \
        &::testing::Test::SetUpTestSuite,                                                                              \
        &::testing::Test::TearDownTestSuite                                                                            \
    );                                                                                                                 \
    }                                                                                                                  \
    void PB_TEST_CLASS_NAME_(TestSuiteName, TestName)::TestBody()

#define TEST_F(TestFixtureName, TestName)                                                                              \
    namespace {                                                                                                        \
    class PB_TEST_CLASS_NAME_(TestFixtureName, TestName) final : public TestFixtureName {                              \
    public:                                                                                                            \
        PB_TEST_CLASS_NAME_(TestFixtureName, TestName)() = default;                                                    \
        void run() {                                                                                                   \
            struct TearDownGuard {                                                                                     \
                PB_TEST_CLASS_NAME_(TestFixtureName, TestName) & self;                                                 \
                ~TearDownGuard() { self.runTearDown(); }                                                               \
            } guard{*this};                                                                                            \
            try {                                                                                                      \
                this->SetUp();                                                                                         \
                this->TestBody();                                                                                      \
            } catch (::testing::internal::AssertionAbort const&) {}                                                    \
        }                                                                                                              \
        void runTearDown() {                                                                                           \
            try {                                                                                                      \
                this->TearDown();                                                                                      \
            } catch (::testing::internal::AssertionAbort const&) {                                                     \
            } catch (::testing::internal::TestSkipped const&) {                                                        \
            } catch (std::exception const& ex) {                                                                       \
                ::testing::internal::recordFailure(                                                                    \
                    __FILE__,                                                                                          \
                    __LINE__,                                                                                          \
                    std::string("Unhandled std::exception in TearDown: ") + ex.what(),                                 \
                    true                                                                                               \
                );                                                                                                     \
            } catch (...) {                                                                                            \
                ::testing::internal::recordFailure(                                                                    \
                    __FILE__,                                                                                          \
                    __LINE__,                                                                                          \
                    "Unhandled unknown exception in TearDown",                                                         \
                    true                                                                                               \
                );                                                                                                     \
            }                                                                                                          \
        }                                                                                                              \
        void TestBody();                                                                                               \
    };                                                                                                                 \
    void PB_TEST_CONCAT_(pb_test_entry_, PB_TEST_CLASS_NAME_(TestFixtureName, TestName))() {                           \
        PB_TEST_CLASS_NAME_(TestFixtureName, TestName) fixture;                                                        \
        fixture.run();                                                                                                 \
    }                                                                                                                  \
    ::testing::internal::AutoRegistrar PB_TEST_CONCAT_(pb_test_reg_, PB_TEST_CLASS_NAME_(TestFixtureName, TestName))(  \
        #TestFixtureName,                                                                                              \
        #TestName,                                                                                                     \
        __FILE__,                                                                                                      \
        __LINE__,                                                                                                      \
        &PB_TEST_CONCAT_(pb_test_entry_, PB_TEST_CLASS_NAME_(TestFixtureName, TestName)),                              \
        &TestFixtureName::SetUpTestSuite,                                                                              \
        &TestFixtureName::TearDownTestSuite                                                                            \
    );                                                                                                                 \
    }                                                                                                                  \
    void PB_TEST_CLASS_NAME_(TestFixtureName, TestName)::TestBody()

#define RUN_ALL_TESTS() ::testing::RunAllTests()

#define SCOPED_TRACE(message)                                                                                          \
    ::testing::internal::ScopedTraceGuard PB_TEST_CONCAT_(pb_test_trace_, __LINE__)(                                   \
        __FILE__,                                                                                                      \
        __LINE__,                                                                                                      \
        ::testing::Message() << (message)                                                                              \
    )

#define PB_TEST_NONFATAL_FAILURE_(message)                                                                             \
    ::testing::internal::NonFatalAssertHelper(__FILE__, __LINE__, message) = ::testing::Message()

#define PB_TEST_FATAL_FAILURE_(message)                                                                                \
    ::testing::internal::FatalAssertHelper(__FILE__, __LINE__, message) = ::testing::Message()

#define PB_TEST_ASSERT_(expression, on_failure)                                                                        \
    switch (0)                                                                                                         \
    case 0:                                                                                                            \
    default:                                                                                                           \
        if (::testing::internal::AssertionResult const pb_test_ar = (expression))                                      \
            ;                                                                                                          \
        else on_failure(pb_test_ar.message)

#define SUCCEED() ::testing::internal::Voidify() = ::testing::Message()

#define ADD_FAILURE()                                                                                                  \
    switch (0)                                                                                                         \
    case 0:                                                                                                            \
    default:                                                                                                           \
        PB_TEST_NONFATAL_FAILURE_("Failed")

#define FAIL()                                                                                                         \
    switch (0)                                                                                                         \
    case 0:                                                                                                            \
    default:                                                                                                           \
        PB_TEST_FATAL_FAILURE_("Failed")

#define SKIP_TEST()                                                                                                    \
    switch (0)                                                                                                         \
    case 0:                                                                                                            \
    default:                                                                                                           \
        ::testing::internal::SkipHelper(__FILE__, __LINE__) = ::testing::Message()

#define EXPECT_TRUE(cond)                                                                                              \
    PB_TEST_ASSERT_(::testing::internal::checkBool(#cond, static_cast<bool>(cond), true), PB_TEST_NONFATAL_FAILURE_)
#define ASSERT_TRUE(cond)                                                                                              \
    PB_TEST_ASSERT_(::testing::internal::checkBool(#cond, static_cast<bool>(cond), true), PB_TEST_FATAL_FAILURE_)
#define EXPECT_FALSE(cond)                                                                                             \
    PB_TEST_ASSERT_(::testing::internal::checkBool(#cond, static_cast<bool>(cond), false), PB_TEST_NONFATAL_FAILURE_)
#define ASSERT_FALSE(cond)                                                                                             \
    PB_TEST_ASSERT_(::testing::internal::checkBool(#cond, static_cast<bool>(cond), false), PB_TEST_FATAL_FAILURE_)

#define EXPECT_EQ(actual, expected)                                                                                    \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<                                                                             \
            ::testing::internal::BinaryOp::Eq>(#actual, #expected, (actual), (expected))),                             \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_EQ(actual, expected)                                                                                    \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<                                                                             \
            ::testing::internal::BinaryOp::Eq>(#actual, #expected, (actual), (expected))),                             \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_NE(actual, expected)                                                                                    \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<                                                                             \
            ::testing::internal::BinaryOp::Ne>(#actual, #expected, (actual), (expected))),                             \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_NE(actual, expected)                                                                                    \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<                                                                             \
            ::testing::internal::BinaryOp::Ne>(#actual, #expected, (actual), (expected))),                             \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_LT(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Lt>(#a, #b, (a), (b))),                       \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_LT(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Lt>(#a, #b, (a), (b))),                       \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_LE(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Le>(#a, #b, (a), (b))),                       \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_LE(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Le>(#a, #b, (a), (b))),                       \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_GT(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Gt>(#a, #b, (a), (b))),                       \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_GT(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Gt>(#a, #b, (a), (b))),                       \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_GE(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Ge>(#a, #b, (a), (b))),                       \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_GE(a, b)                                                                                                \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkBinary<::testing::internal::BinaryOp::Ge>(#a, #b, (a), (b))),                       \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )

#define EXPECT_NEAR(actual, expected, absError)                                                                        \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkNear(#actual, #expected, #absError, (actual), (expected), (absError))),             \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_NEAR(actual, expected, absError)                                                                        \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkNear(#actual, #expected, #absError, (actual), (expected), (absError))),             \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_DOUBLE_EQ(actual, expected)                                                                             \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkFloatEq(#actual, #expected, (actual), (expected), 1e-9)),                           \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_DOUBLE_EQ(actual, expected)                                                                             \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkFloatEq(#actual, #expected, (actual), (expected), 1e-9)),                           \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_FLOAT_EQ(actual, expected)                                                                              \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkFloatEq(#actual, #expected, (actual), (expected), 1e-5)),                           \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_FLOAT_EQ(actual, expected)                                                                              \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkFloatEq(#actual, #expected, (actual), (expected), 1e-5)),                           \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )

#define EXPECT_STREQ(actual, expected)                                                                                 \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkStrCmp(#actual, #expected, (actual), (expected), true)),                            \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_STREQ(actual, expected)                                                                                 \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkStrCmp(#actual, #expected, (actual), (expected), true)),                            \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )
#define EXPECT_STRNE(actual, expected)                                                                                 \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkStrCmp(#actual, #expected, (actual), (expected), false)),                           \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
#define ASSERT_STRNE(actual, expected)                                                                                 \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkStrCmp(#actual, #expected, (actual), (expected), false)),                           \
        PB_TEST_FATAL_FAILURE_                                                                                         \
    )

#define PB_TEST_TEST_THROW_(statement, expected_exception, on_failure)                                                 \
    switch (0)                                                                                                         \
    case 0:                                                                                                            \
    default:                                                                                                           \
        if (::testing::internal::AssertionResult const pb_test_throw_ar =                                              \
                [&]() -> ::testing::internal::AssertionResult {                                                        \
                using TestExpectedExc_ = std::remove_cvref_t<expected_exception>;                                      \
                try {                                                                                                  \
                    statement;                                                                                         \
                } catch (TestExpectedExc_ const&) {                                                                    \
                    return ::testing::internal::AssertionSuccess();                                                    \
                } catch (...) {                                                                                        \
                    std::string detail = "it throws a different type.";                                                \
                    try {                                                                                              \
                        throw;                                                                                         \
                    } catch (std::exception const& test_ex) {                                                          \
                        detail = std::string("it throws a std::exception: ") + test_ex.what();                         \
                    } catch (...) {}                                                                                   \
                    return ::testing::internal::AssertionFailureWith(                                                  \
                        std::string("Expected: ") + #statement + " throws an exception of type " + #expected_exception \
                        + ".\n  Actual: " + detail                                                                     \
                    );                                                                                                 \
                }                                                                                                      \
                return ::testing::internal::AssertionFailureWith(                                                      \
                    std::string("Expected: ") + #statement + " throws an exception of type " + #expected_exception     \
                    + ".\n  Actual: it throws nothing."                                                                \
                );                                                                                                     \
            }())                                                                                                       \
            ;                                                                                                          \
        else on_failure(pb_test_throw_ar.message)

#define PB_TEST_TEST_NO_THROW_(statement, on_failure)                                                                  \
    switch (0)                                                                                                         \
    case 0:                                                                                                            \
    default:                                                                                                           \
        if (::testing::internal::AssertionResult const pb_test_nothrow_ar =                                            \
                [&]() -> ::testing::internal::AssertionResult {                                                        \
                try {                                                                                                  \
                    statement;                                                                                         \
                    return ::testing::internal::AssertionSuccess();                                                    \
                } catch (::testing::internal::AssertionAbort const&) {                                                 \
                    throw;                                                                                             \
                } catch (::testing::internal::TestSkipped const&) {                                                    \
                    throw;                                                                                             \
                } catch (std::exception const& test_ex) {                                                              \
                    return ::testing::internal::AssertionFailureWith(                                                  \
                        std::string("Expected: ") + #statement                                                         \
                        + " doesn't throw an exception.\n  Actual: it throws std::exception: " + test_ex.what()        \
                    );                                                                                                 \
                } catch (...) {                                                                                        \
                    return ::testing::internal::AssertionFailureWith(                                                  \
                        std::string("Expected: ") + #statement                                                         \
                        + " doesn't throw an exception.\n  Actual: it throws an unknown exception."                    \
                    );                                                                                                 \
                }                                                                                                      \
            }())                                                                                                       \
            ;                                                                                                          \
        else on_failure(pb_test_nothrow_ar.message)

#define EXPECT_THROW(statement, expected_exception)                                                                    \
    PB_TEST_TEST_THROW_(statement, expected_exception, PB_TEST_NONFATAL_FAILURE_)
#define ASSERT_THROW(statement, expected_exception)                                                                    \
    PB_TEST_TEST_THROW_(statement, expected_exception, PB_TEST_FATAL_FAILURE_)

#define EXPECT_NO_THROW(statement) PB_TEST_TEST_NO_THROW_(statement, PB_TEST_NONFATAL_FAILURE_)
#define ASSERT_NO_THROW(statement) PB_TEST_TEST_NO_THROW_(statement, PB_TEST_FATAL_FAILURE_)

#define EXPECT_CONTAINS(haystack, needle)                                                                              \
    PB_TEST_ASSERT_(                                                                                                   \
        (::testing::internal::checkContains(#haystack, #needle, (haystack), (needle))),                                \
        PB_TEST_NONFATAL_FAILURE_                                                                                      \
    )
