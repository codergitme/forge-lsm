#include "forge/status.h"

#include <cstring>

namespace forge {

const char* Status::CopyState(const char* state) {
  uint32_t size = 0;
  std::memcpy(&size, state, sizeof(size));
  char* result = new char[size + 5];
  std::memcpy(result, state, size + 5);
  return result;
}

Status::Status(Code code, std::string_view msg, std::string_view msg2) {
  const uint32_t len1 = static_cast<uint32_t>(msg.size());
  const uint32_t len2 = static_cast<uint32_t>(msg2.size());
  const uint32_t size = len1 + (len2 > 0 ? 2 + len2 : 0);
  char* result = new char[size + 5];
  std::memcpy(result, &size, sizeof(size));
  result[4] = static_cast<char>(code);
  if (len1 > 0) {
    std::memcpy(result + 5, msg.data(), len1);
  }
  if (len2 > 0) {
    result[5 + len1] = ':';
    result[6 + len1] = ' ';
    std::memcpy(result + 7 + len1, msg2.data(), len2);
  }
  state_ = result;
}

std::string Status::ToString() const {
  if (state_ == nullptr) {
    return "OK";
  }

  const char* type = nullptr;
  switch (code()) {
    case Code::kOk:
      type = "OK";
      break;
    case Code::kNotFound:
      type = "NotFound: ";
      break;
    case Code::kCorruption:
      type = "Corruption: ";
      break;
    case Code::kNotSupported:
      type = "Not supported: ";
      break;
    case Code::kInvalidArgument:
      type = "Invalid argument: ";
      break;
    case Code::kIOError:
      type = "IO error: ";
      break;
    case Code::kAborted:
      type = "Aborted: ";
      break;
    case Code::kBusy:
      type = "Busy: ";
      break;
    default:
      type = "Unknown code: ";
      break;
  }

  std::string result(type);
  uint32_t length = 0;
  std::memcpy(&length, state_, sizeof(length));
  result.append(state_ + 5, length);
  return result;
}

}  // namespace forge
