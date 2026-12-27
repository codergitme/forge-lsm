#ifndef FORGE_STATUS_H_
#define FORGE_STATUS_H_

#include <cstdint>
#include <string>
#include <string_view>

namespace forge {

/// Return code and optional message representing the outcome of an operation.
///
/// An OK status performs zero heap allocations. Copy and move semantics are
/// supported; moved-from instances are left in the OK state.
class Status {
 public:
  enum class Code : uint8_t {
    kOk = 0,
    kNotFound = 1,
    kCorruption = 2,
    kNotSupported = 3,
    kInvalidArgument = 4,
    kIOError = 5,
    kAborted = 6,
    kBusy = 7,
  };

  /// Constructs an OK status.
  Status() noexcept : state_(nullptr) {}
  ~Status();

  Status(const Status& rhs);
  Status& operator=(const Status& rhs);
  Status(Status&& rhs) noexcept : state_(rhs.state_) { rhs.state_ = nullptr; }
  Status& operator=(Status&& rhs) noexcept;

  static Status OK() noexcept { return Status(); }

  static Status NotFound(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kNotFound, msg, msg2);
  }
  static Status Corruption(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kCorruption, msg, msg2);
  }
  static Status NotSupported(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kNotSupported, msg, msg2);
  }
  static Status InvalidArgument(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kInvalidArgument, msg, msg2);
  }
  static Status IOError(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kIOError, msg, msg2);
  }
  static Status Aborted(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kAborted, msg, msg2);
  }
  static Status Busy(std::string_view msg, std::string_view msg2 = {}) {
    return Status(Code::kBusy, msg, msg2);
  }

  bool ok() const noexcept { return state_ == nullptr; }

  Code code() const noexcept {
    return state_ == nullptr ? Code::kOk : static_cast<Code>(state_[4]);
  }

  bool IsNotFound() const noexcept { return code() == Code::kNotFound; }
  bool IsCorruption() const noexcept { return code() == Code::kCorruption; }
  bool IsNotSupported() const noexcept { return code() == Code::kNotSupported; }
  bool IsInvalidArgument() const noexcept { return code() == Code::kInvalidArgument; }
  bool IsIOError() const noexcept { return code() == Code::kIOError; }
  bool IsAborted() const noexcept { return code() == Code::kAborted; }
  bool IsBusy() const noexcept { return code() == Code::kBusy; }

  /// Returns a human-readable string describing the status.
  std::string ToString() const;

 private:
  Status(Code code, std::string_view msg, std::string_view msg2);
  static const char* CopyState(const char* state);

  // OK status has a null state_. Otherwise state_ points to:
  //   state_[0..3] : uint32_t length of message
  //   state_[4]    : uint8_t Code
  //   state_[5..]  : message bytes
  const char* state_;
};

inline Status::Status(const Status& rhs)
    : state_(rhs.state_ == nullptr ? nullptr : CopyState(rhs.state_)) {}

inline Status::~Status() { delete[] state_; }

inline Status& Status::operator=(const Status& rhs) {
  if (this != &rhs) {
    delete[] state_;
    state_ = (rhs.state_ == nullptr) ? nullptr : CopyState(rhs.state_);
  }
  return *this;
}

inline Status& Status::operator=(Status&& rhs) noexcept {
  if (this != &rhs) {
    delete[] state_;
    state_ = rhs.state_;
    rhs.state_ = nullptr;
  }
  return *this;
}

}  // namespace forge

#endif  // FORGE_STATUS_H_
