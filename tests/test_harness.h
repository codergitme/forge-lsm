#ifndef FORGE_TESTS_TEST_HARNESS_H_
#define FORGE_TESTS_TEST_HARNESS_H_

#include <atomic>
#include <chrono>
#include <cstdint>
#include <filesystem>
#include <functional>
#include <iomanip>
#include <iostream>
#include <sstream>
#include <stdexcept>
#include <string>
#include <unistd.h>
#include <vector>

#include "forge/status.h"

namespace forge::test {

struct TestCase {
  std::string name;
  std::function<void()> fn;
};

inline std::vector<TestCase>& Registry() {
  static std::vector<TestCase> cases;
  return cases;
}

struct TestRegistrar {
  TestRegistrar(const char* suite, const char* name, std::function<void()> fn) {
    Registry().push_back(TestCase{std::string(suite) + "." + name, std::move(fn)});
  }
};

class AssertionError : public std::runtime_error {
 public:
  explicit AssertionError(const std::string& msg) : std::runtime_error(msg) {}
};

inline std::string FormatFailure(const char* file, int line,
                                 const std::string& msg) {
  std::ostringstream oss;
  oss << file << ":" << line << ": " << msg;
  return oss.str();
}

template <typename A, typename B>
inline std::string FormatBinOp(const char* file, int line, const char* expr_a,
                               const char* op, const char* expr_b, const A& a,
                               const B& b) {
  std::ostringstream oss;
  oss << file << ":" << line << ": expected (" << expr_a << " " << op << " "
      << expr_b << "), got (" << a << " vs " << b << ")";
  return oss.str();
}

class TempDir {
 public:
  explicit TempDir(const std::string& prefix = "forge_test") {
    static std::atomic<uint64_t> counter{0};
    auto id = counter.fetch_add(1, std::memory_order_relaxed);
    auto now = std::chrono::steady_clock::now().time_since_epoch().count();
    path_ = "/tmp/" + prefix + "_" + std::to_string(getpid()) + "_" +
            std::to_string(now) + "_" + std::to_string(id);
    std::filesystem::remove_all(path_);
    std::filesystem::create_directories(path_);
  }

  ~TempDir() {
    std::error_code ec;
    std::filesystem::remove_all(path_, ec);
  }

  TempDir(const TempDir&) = delete;
  TempDir& operator=(const TempDir&) = delete;

  const std::string& path() const { return path_; }

  std::string file(const std::string& name) const {
    return path_ + "/" + name;
  }

 private:
  std::string path_;
};

inline int RunAllTests() {
  const auto& cases = Registry();
  int passed = 0;
  int failed = 0;
  auto suite_start = std::chrono::steady_clock::now();

  std::cout << "[==========] Running " << cases.size() << " test(s).\n";
  for (const auto& tc : cases) {
    auto t0 = std::chrono::steady_clock::now();
    try {
      tc.fn();
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
      std::cout << "[       OK ] " << tc.name << " (" << ms << " ms)\n";
      ++passed;
    } catch (const std::exception& e) {
      auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                    std::chrono::steady_clock::now() - t0)
                    .count();
      std::cout << "[  FAILED  ] " << tc.name << " (" << ms << " ms)\n"
                << "             " << e.what() << "\n";
      ++failed;
    }
  }

  auto total_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now() - suite_start)
                      .count();
  std::cout << "[==========] " << passed << " passed, " << failed << " failed ("
            << total_ms << " ms total).\n";
  return failed == 0 ? 0 : 1;
}

}  // namespace forge::test

#define FORGE_TEST_CONCAT_IMPL(a, b) a##b
#define FORGE_TEST_CONCAT(a, b) FORGE_TEST_CONCAT_IMPL(a, b)

#define TEST(suite, name)                                                     \
  static void FORGE_TEST_CONCAT(test_fn_, __LINE__)();                        \
  static ::forge::test::TestRegistrar FORGE_TEST_CONCAT(test_reg_, __LINE__)( \
      #suite, #name, FORGE_TEST_CONCAT(test_fn_, __LINE__));                  \
  static void FORGE_TEST_CONCAT(test_fn_, __LINE__)()

#define ASSERT_TRUE(cond)                                                     \
  do {                                                                        \
    if (!(cond)) {                                                            \
      throw ::forge::test::AssertionError(::forge::test::FormatFailure(       \
          __FILE__, __LINE__, "expected true: " #cond));                      \
    }                                                                         \
  } while (0)

#define ASSERT_FALSE(cond)                                                    \
  do {                                                                        \
    if ((cond)) {                                                             \
      throw ::forge::test::AssertionError(::forge::test::FormatFailure(       \
          __FILE__, __LINE__, "expected false: " #cond));                     \
    }                                                                         \
  } while (0)

#define ASSERT_EQ(a, b)                                                       \
  do {                                                                        \
    const auto& _a = (a);                                                     \
    const auto& _b = (b);                                                     \
    if (!(_a == _b)) {                                                        \
      throw ::forge::test::AssertionError(::forge::test::FormatBinOp(         \
          __FILE__, __LINE__, #a, "==", #b, _a, _b));                         \
    }                                                                         \
  } while (0)

#define ASSERT_NE(a, b)                                                       \
  do {                                                                        \
    const auto& _a = (a);                                                     \
    const auto& _b = (b);                                                     \
    if (!(_a != _b)) {                                                        \
      throw ::forge::test::AssertionError(::forge::test::FormatBinOp(         \
          __FILE__, __LINE__, #a, "!=", #b, _a, _b));                         \
    }                                                                         \
  } while (0)

#define ASSERT_LT(a, b)                                                       \
  do {                                                                        \
    const auto& _a = (a);                                                     \
    const auto& _b = (b);                                                     \
    if (!(_a < _b)) {                                                         \
      throw ::forge::test::AssertionError(::forge::test::FormatBinOp(         \
          __FILE__, __LINE__, #a, "<", #b, _a, _b));                          \
    }                                                                         \
  } while (0)

#define ASSERT_LE(a, b)                                                       \
  do {                                                                        \
    const auto& _a = (a);                                                     \
    const auto& _b = (b);                                                     \
    if (!(_a <= _b)) {                                                        \
      throw ::forge::test::AssertionError(::forge::test::FormatBinOp(         \
          __FILE__, __LINE__, #a, "<=", #b, _a, _b));                         \
    }                                                                         \
  } while (0)

#define ASSERT_GT(a, b)                                                       \
  do {                                                                        \
    const auto& _a = (a);                                                     \
    const auto& _b = (b);                                                     \
    if (!(_a > _b)) {                                                         \
      throw ::forge::test::AssertionError(::forge::test::FormatBinOp(         \
          __FILE__, __LINE__, #a, ">", #b, _a, _b));                          \
    }                                                                         \
  } while (0)

#define ASSERT_GE(a, b)                                                       \
  do {                                                                        \
    const auto& _a = (a);                                                     \
    const auto& _b = (b);                                                     \
    if (!(_a >= _b)) {                                                        \
      throw ::forge::test::AssertionError(::forge::test::FormatBinOp(         \
          __FILE__, __LINE__, #a, ">=", #b, _a, _b));                         \
    }                                                                         \
  } while (0)

#define ASSERT_OK(status_expr)                                                \
  do {                                                                        \
    const ::forge::Status _s = (status_expr);                                 \
    if (!_s.ok()) {                                                           \
      throw ::forge::test::AssertionError(::forge::test::FormatFailure(       \
          __FILE__, __LINE__, "expected OK, got: " + _s.ToString()));         \
    }                                                                         \
  } while (0)

#define ASSERT_NOT_FOUND(status_expr)                                         \
  do {                                                                        \
    const ::forge::Status _s = (status_expr);                                 \
    if (!_s.IsNotFound()) {                                                   \
      throw ::forge::test::AssertionError(::forge::test::FormatFailure(       \
          __FILE__, __LINE__, "expected NotFound, got: " + _s.ToString()));   \
    }                                                                         \
  } while (0)

#define ASSERT_CORRUPTION(status_expr)                                        \
  do {                                                                        \
    const ::forge::Status _s = (status_expr);                                 \
    if (!_s.IsCorruption()) {                                                 \
      throw ::forge::test::AssertionError(::forge::test::FormatFailure(       \
          __FILE__, __LINE__, "expected Corruption, got: " + _s.ToString())); \
    }                                                                         \
  } while (0)

#define FORGE_TEST_MAIN()                                                     \
  int main() { return ::forge::test::RunAllTests(); }

#endif  // FORGE_TESTS_TEST_HARNESS_H_
