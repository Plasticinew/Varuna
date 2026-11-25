#pragma once

#include <memory>
#include <string>
#include <utility>

namespace raid {

enum class StatusCode : int {
    kOk = 0,
    kInvalidArgument = 1,
    kNotConnected = 2,
    kTimeout = 3,
    kTransportError = 4,
    kAllPathsFailed = 5,
    kNotSupported = 6,
    kOutOfBounds = 7,
    kAlreadyExists = 8,
    kNotFound = 9,
    kAgain = 10,
    kInternal = 11,
};

inline const char* StatusCodeName(StatusCode code) {
    switch (code) {
        case StatusCode::kOk:
            return "OK";
        case StatusCode::kInvalidArgument:
            return "InvalidArgument";
        case StatusCode::kNotConnected:
            return "NotConnected";
        case StatusCode::kTimeout:
            return "Timeout";
        case StatusCode::kTransportError:
            return "TransportError";
        case StatusCode::kAllPathsFailed:
            return "AllPathsFailed";
        case StatusCode::kNotSupported:
            return "NotSupported";
        case StatusCode::kOutOfBounds:
            return "OutOfBounds";
        case StatusCode::kAlreadyExists:
            return "AlreadyExists";
        case StatusCode::kNotFound:
            return "NotFound";
        case StatusCode::kAgain:
            return "Again";
        case StatusCode::kInternal:
            return "Internal";
    }
    return "Unknown";
}

// Lightweight value-type error carrier. Zero heap allocation on the happy path.
class Status {
public:
    Status() = default;
    Status(StatusCode code, std::string message)
        : code_(code),
          message_(message.empty() ? nullptr : std::make_unique<std::string>(std::move(message))) {}

    Status(const Status& other)
        : code_(other.code_),
          message_(other.message_ ? std::make_unique<std::string>(*other.message_) : nullptr) {}

    Status& operator=(const Status& other) {
        if (this != &other) {
            code_ = other.code_;
            message_ = other.message_ ? std::make_unique<std::string>(*other.message_) : nullptr;
        }
        return *this;
    }

    Status(Status&&) noexcept = default;
    Status& operator=(Status&&) noexcept = default;

    static Status Ok() noexcept { return Status(); }
    static Status InvalidArgument(std::string msg) {
        return Status(StatusCode::kInvalidArgument, std::move(msg));
    }
    static Status NotConnected(std::string msg) {
        return Status(StatusCode::kNotConnected, std::move(msg));
    }
    static Status Timeout(std::string msg) {
        return Status(StatusCode::kTimeout, std::move(msg));
    }
    static Status TransportError(std::string msg) {
        return Status(StatusCode::kTransportError, std::move(msg));
    }
    static Status AllPathsFailed(std::string msg) {
        return Status(StatusCode::kAllPathsFailed, std::move(msg));
    }
    static Status NotSupported(std::string msg) {
        return Status(StatusCode::kNotSupported, std::move(msg));
    }
    static Status OutOfBounds(std::string msg) {
        return Status(StatusCode::kOutOfBounds, std::move(msg));
    }
    static Status AlreadyExists(std::string msg) {
        return Status(StatusCode::kAlreadyExists, std::move(msg));
    }
    static Status NotFound(std::string msg) {
        return Status(StatusCode::kNotFound, std::move(msg));
    }
    static Status Again(std::string msg) {
        return Status(StatusCode::kAgain, std::move(msg));
    }
    static Status Internal(std::string msg) {
        return Status(StatusCode::kInternal, std::move(msg));
    }

    bool ok() const { return code_ == StatusCode::kOk; }
    explicit operator bool() const { return ok(); }

    StatusCode code() const noexcept { return code_; }
    const std::string& message() const {
        static const std::string kEmpty;
        return message_ ? *message_ : kEmpty;
    }

    // Recoverable transport errors trigger R-AID failover / downgrade.
    bool IsRecoverableTransportError() const {
        return code_ == StatusCode::kTransportError ||
               code_ == StatusCode::kTimeout ||
               code_ == StatusCode::kNotConnected;
    }

    std::string ToString() const {
        if (ok()) {
            return "OK";
        }
        if (!message_ || message_->empty()) {
            return StatusCodeName(code_);
        }
        return std::string(StatusCodeName(code_)) + ": " + *message_;
    }

private:
    StatusCode code_ = StatusCode::kOk;
    std::unique_ptr<std::string> message_;
};

}  // namespace raid
