// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.

#include "qosfabric/net.hpp"

#include <algorithm>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <optional>
#include <string>
#include <vector>

#include "qosfabric/checked.hpp"
#include "qosfabric/crypto.hpp"

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#ifndef NOMINMAX
#define NOMINMAX
#endif
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/types.h>
#include <unistd.h>
#endif

namespace qosfabric {
namespace {

#ifdef _WIN32
using NativeSocket = SOCKET;
constexpr NativeSocket kInvalidSocket = INVALID_SOCKET;
#else
using NativeSocket = int;
constexpr NativeSocket kInvalidSocket = -1;
#endif

constexpr std::size_t kFrameHeaderBytes = 8;

// A send to a peer that has closed must fail, not end the process.
#if !defined(_WIN32) && defined(MSG_NOSIGNAL)
constexpr int kSendFlags = MSG_NOSIGNAL;
#else
constexpr int kSendFlags = 0;
#endif

using Clock = std::chrono::steady_clock;

int last_error_code() noexcept {
#ifdef _WIN32
  return ::WSAGetLastError();
#else
  return errno;
#endif
}

void close_native(NativeSocket socket) noexcept {
  if (socket == kInvalidSocket) {
    return;
  }
#ifdef _WIN32
  ::closesocket(socket);
#else
  ::close(socket);
#endif
}

// A signal interrupted the call; nothing is wrong with the socket.
bool interrupted_call() noexcept {
#ifdef _WIN32
  return false;
#else
  return errno == EINTR;
#endif
}

// A socket must not live on in a child process: the port or the connection
// would stay open after this process has closed it.
void keep_from_children(NativeSocket socket) noexcept {
#ifdef _WIN32
  (void)::SetHandleInformation(reinterpret_cast<HANDLE>(socket), HANDLE_FLAG_INHERIT, 0);
#else
  (void)::fcntl(socket, F_SETFD, FD_CLOEXEC);
#ifdef SO_NOSIGPIPE
  const int on = 1;
  (void)::setsockopt(socket, SOL_SOCKET, SO_NOSIGPIPE, &on, sizeof(on));
#endif
#endif
}

NativeSocket open_stream_socket() noexcept {
#ifdef _WIN32
  return ::WSASocketW(AF_INET, SOCK_STREAM, IPPROTO_TCP, nullptr, 0,
                      WSA_FLAG_OVERLAPPED | WSA_FLAG_NO_HANDLE_INHERIT);
#else
  const NativeSocket socket = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  if (socket != kInvalidSocket) {
    keep_from_children(socket);
  }
  return socket;
#endif
}

std::optional<Clock::time_point> deadline_after(std::uint32_t timeout_ms) {
  if (timeout_ms == 0) {
    return std::nullopt;
  }
  return Clock::now() + std::chrono::milliseconds(timeout_ms);
}

// Waits until a receive would not block. False means the deadline passed
// first; a broken socket counts as ready, because the receive reports why.
bool wait_readable(NativeSocket socket, Clock::time_point deadline) noexcept {
  while (true) {
    const long long left =
        std::chrono::ceil<std::chrono::milliseconds>(deadline - Clock::now()).count();
    const int wait_ms = static_cast<int>(std::clamp<long long>(left, 0, 60'000));
#ifdef _WIN32
    WSAPOLLFD entry{};
    entry.fd = socket;
    entry.events = POLLRDNORM;
    const int ready = ::WSAPoll(&entry, 1, wait_ms);
#else
    pollfd entry{};
    entry.fd = socket;
    entry.events = POLLIN;
    const int ready = ::poll(&entry, 1, wait_ms);
#endif
    if (ready > 0 || (ready < 0 && !interrupted_call())) {
      return true;
    }
    if (left <= 0) {
      return false;
    }
  }
}

// Fills the whole buffer. The deadline covers all of it and does not start
// again with every piece that arrives.
Result<void> receive_all(NativeSocket socket, std::uint8_t* out, std::size_t count,
                         const std::optional<Clock::time_point>& deadline) {
  std::size_t received = 0;
  while (received < count) {
    if (deadline.has_value() && !wait_readable(socket, *deadline)) {
      return make_error(ErrorCode::IoError, "the receive timeout elapsed");
    }
    const std::size_t chunk = std::min<std::size_t>(count - received, 1u << 20);
#ifdef _WIN32
    const int got =
        ::recv(socket, reinterpret_cast<char*>(out + received), static_cast<int>(chunk), 0);
#else
    const ssize_t got = ::recv(socket, static_cast<void*>(out + received), chunk, 0);
#endif
    if (got == 0) {
      return make_error(ErrorCode::IoError, "the peer closed the connection");
    }
    if (got < 0) {
      if (interrupted_call()) {
        continue;
      }
      return make_error(ErrorCode::IoError, last_socket_error());
    }
    received += static_cast<std::size_t>(got);
  }
  return {};
}

Result<void> set_timeout(NativeSocket socket, int option, std::uint32_t timeout_ms) {
#ifdef _WIN32
  const DWORD value = static_cast<DWORD>(timeout_ms);
  if (::setsockopt(socket, SOL_SOCKET, option, reinterpret_cast<const char*>(&value),
                   sizeof(value)) != 0) {
    return make_error(ErrorCode::IoError, last_socket_error());
  }
#else
  timeval value{};
  value.tv_sec = static_cast<decltype(value.tv_sec)>(timeout_ms / 1000u);
  value.tv_usec = static_cast<decltype(value.tv_usec)>((timeout_ms % 1000u) * 1000u);
  if (::setsockopt(socket, SOL_SOCKET, option, &value, sizeof(value)) != 0) {
    return make_error(ErrorCode::IoError, last_socket_error());
  }
#endif
  return {};
}

}  // namespace

std::string last_socket_error() {
  const int code = last_error_code();
#ifdef _WIN32
  char* buffer = nullptr;
  const DWORD length = ::FormatMessageA(
      FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
      nullptr, static_cast<DWORD>(code), 0, reinterpret_cast<char*>(&buffer), 0, nullptr);
  std::string text = "socket error " + std::to_string(code);
  if (length > 0 && buffer != nullptr) {
    text += ": ";
    text.append(buffer, length);
    ::LocalFree(buffer);
  }
  if (text.size() > limits::kMaxErrorDetailBytes) {
    text.resize(limits::kMaxErrorDetailBytes);
  }
  return text;
#else
  return std::string("socket error ") + std::to_string(code) + ": " + std::strerror(code);
#endif
}

Result<void> net_init() {
#ifdef _WIN32
  static const bool initialized = [] {
    WSADATA data{};
    return ::WSAStartup(MAKEWORD(2, 2), &data) == 0;
  }();
  if (!initialized) {
    return make_error(ErrorCode::IoError, "socket layer initialization failed");
  }
#endif
  return {};
}

TcpSocket::TcpSocket(TcpSocket&& other) noexcept
    : handle_(other.handle_), receive_timeout_ms_(other.receive_timeout_ms_) {
  other.handle_ = -1;
}

TcpSocket& TcpSocket::operator=(TcpSocket&& other) noexcept {
  if (this != &other) {
    close();
    handle_ = other.handle_;
    receive_timeout_ms_ = other.receive_timeout_ms_;
    other.handle_ = -1;
  }
  return *this;
}

TcpSocket::~TcpSocket() { close(); }

void TcpSocket::close() noexcept {
  if (handle_ >= 0) {
    close_native(static_cast<NativeSocket>(handle_));
    handle_ = -1;
  }
}

Result<void> TcpSocket::set_receive_timeout_ms(std::uint32_t timeout_ms) const {
  if (!valid()) {
    return make_error(ErrorCode::InvalidArgument, "socket is not open");
  }
  const auto set = set_timeout(static_cast<NativeSocket>(handle_), SO_RCVTIMEO, timeout_ms);
  if (set) {
    receive_timeout_ms_ = timeout_ms;
  }
  return set;
}

Result<void> TcpSocket::set_send_timeout_ms(std::uint32_t timeout_ms) const {
  if (!valid()) {
    return make_error(ErrorCode::InvalidArgument, "socket is not open");
  }
  return set_timeout(static_cast<NativeSocket>(handle_), SO_SNDTIMEO, timeout_ms);
}

void TcpSocket::end_stream(std::uint32_t timeout_ms) const noexcept {
  if (!valid()) {
    return;
  }
  const NativeSocket socket = static_cast<NativeSocket>(handle_);
#ifdef _WIN32
  (void)::shutdown(socket, SD_SEND);
#else
  (void)::shutdown(socket, SHUT_WR);
#endif
  const Clock::time_point deadline = Clock::now() + std::chrono::milliseconds(timeout_ms);
  char scrap[4096];
  while (Clock::now() < deadline && wait_readable(socket, deadline)) {
    const auto got = ::recv(socket, scrap, sizeof(scrap), 0);
    if (got == 0 || (got < 0 && !interrupted_call())) {
      return;
    }
  }
}

void TcpSocket::interrupt() const noexcept {
  if (valid()) {
#ifdef _WIN32
    (void)::shutdown(static_cast<NativeSocket>(handle_), SD_BOTH);
#else
    (void)::shutdown(static_cast<NativeSocket>(handle_), SHUT_RDWR);
#endif
  }
}

Result<void> TcpSocket::send_all(const std::vector<std::uint8_t>& bytes) const {
  if (!valid()) {
    return make_error(ErrorCode::InvalidArgument, "socket is not open");
  }
  std::size_t sent = 0;
  while (sent < bytes.size()) {
    const std::size_t remaining = bytes.size() - sent;
    const std::size_t chunk = std::min<std::size_t>(remaining, 1u << 20);
#ifdef _WIN32
    const int written = ::send(static_cast<NativeSocket>(handle_),
                               reinterpret_cast<const char*>(bytes.data() + sent),
                               static_cast<int>(chunk), kSendFlags);
#else
    const ssize_t written = ::send(static_cast<NativeSocket>(handle_),
                                   static_cast<const void*>(bytes.data() + sent), chunk,
                                   kSendFlags);
#endif
    if (written < 0 && interrupted_call()) {
      continue;
    }
    if (written <= 0) {
      return make_error(ErrorCode::IoError, last_socket_error());
    }
    sent += static_cast<std::size_t>(written);
  }
  return {};
}

Result<std::vector<std::uint8_t>> TcpSocket::recv_exact(std::size_t count) const {
  if (!valid()) {
    return make_error(ErrorCode::InvalidArgument, "socket is not open");
  }
  std::vector<std::uint8_t> out(count);
  const auto filled = receive_all(static_cast<NativeSocket>(handle_), out.data(), out.size(),
                                  deadline_after(receive_timeout_ms_));
  if (!filled) {
    return filled.error();
  }
  return out;
}

Result<std::vector<std::uint8_t>> TcpSocket::recv_frame() const {
  if (!valid()) {
    return make_error(ErrorCode::InvalidArgument, "socket is not open");
  }
  const NativeSocket socket = static_cast<NativeSocket>(handle_);
  const auto deadline = deadline_after(receive_timeout_ms_);
  std::vector<std::uint8_t> frame(kFrameHeaderBytes);
  const auto header = receive_all(socket, frame.data(), frame.size(), deadline);
  if (!header) {
    return header.error();
  }
  const std::uint32_t length = static_cast<std::uint32_t>(frame[0]) |
                               (static_cast<std::uint32_t>(frame[1]) << 8) |
                               (static_cast<std::uint32_t>(frame[2]) << 16) |
                               (static_cast<std::uint32_t>(frame[3]) << 24);
  if (length > limits::kMaxWireFrameBytes) {
    // The declared length is rejected before a single byte of body is read or
    // allocated, so a hostile peer cannot drive an allocation.
    return make_error(ErrorCode::TooLarge, "peer declared a frame beyond the wire budget");
  }
  std::size_t total = 0;
  if (!checked_add<std::size_t>(kFrameHeaderBytes, length, total)) {
    return make_error(ErrorCode::Overflow, "frame length arithmetic overflowed");
  }
  frame.resize(total);
  const auto body = receive_all(socket, frame.data() + kFrameHeaderBytes, length, deadline);
  if (!body) {
    return body.error();
  }
  return frame;
}

Result<TcpSocket> listen_loopback(std::uint16_t port, std::uint32_t backlog) {
  const auto init = net_init();
  if (!init) {
    return init.error();
  }
  const NativeSocket socket = open_stream_socket();
  if (socket == kInvalidSocket) {
    return make_error(ErrorCode::IoError, last_socket_error());
  }
  TcpSocket result(static_cast<std::intptr_t>(socket));
  const int reuse = 1;
#ifdef _WIN32
  // SO_REUSEADDR on Windows lets a second socket bind a port that is still
  // listening; exclusive use makes that second bind fail instead.
  (void)::setsockopt(socket, SOL_SOCKET, SO_EXCLUSIVEADDRUSE,
                     reinterpret_cast<const char*>(&reuse), sizeof(reuse));
#else
  (void)::setsockopt(socket, SOL_SOCKET, SO_REUSEADDR, reinterpret_cast<const char*>(&reuse),
                     sizeof(reuse));
#endif

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::bind(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    return make_error(ErrorCode::IoError, std::string("bind failed: ") + last_socket_error());
  }
  if (::listen(socket, static_cast<int>(backlog)) != 0) {
    return make_error(ErrorCode::IoError, std::string("listen failed: ") + last_socket_error());
  }
  return result;
}

Result<std::uint16_t> local_port(const TcpSocket& socket) {
  if (!socket.valid()) {
    return make_error(ErrorCode::InvalidArgument, "socket is not open");
  }
  sockaddr_in address{};
#ifdef _WIN32
  int length = sizeof(address);
#else
  socklen_t length = sizeof(address);
#endif
  if (::getsockname(static_cast<NativeSocket>(socket.native()),
                    reinterpret_cast<sockaddr*>(&address), &length) != 0) {
    return make_error(ErrorCode::IoError, last_socket_error());
  }
  return ntohs(address.sin_port);
}

Result<TcpSocket> accept_connection(const TcpSocket& listener) {
  if (!listener.valid()) {
    return make_error(ErrorCode::InvalidArgument, "listener is not open");
  }
  NativeSocket accepted = kInvalidSocket;
  while (accepted == kInvalidSocket) {
    accepted = ::accept(static_cast<NativeSocket>(listener.native()), nullptr, nullptr);
    if (accepted == kInvalidSocket) {
      // A client that gave up before it was accepted is not a failure of the
      // listener.
#ifdef _WIN32
      const bool client_left = last_error_code() == WSAECONNRESET;
#else
      const int code = last_error_code();
      const bool client_left = code == ECONNABORTED || code == EPROTO || code == EINTR;
#endif
      if (!client_left) {
        return make_error(ErrorCode::IoError, last_socket_error());
      }
    }
  }
  keep_from_children(accepted);
  const int nodelay = 1;
  (void)::setsockopt(accepted, IPPROTO_TCP, TCP_NODELAY,
                     reinterpret_cast<const char*>(&nodelay), sizeof(nodelay));
  return TcpSocket(static_cast<std::intptr_t>(accepted));
}

Result<TcpSocket> connect_loopback(std::uint16_t port, std::uint32_t timeout_ms) {
  const auto init = net_init();
  if (!init) {
    return init.error();
  }
  const NativeSocket socket = open_stream_socket();
  if (socket == kInvalidSocket) {
    return make_error(ErrorCode::IoError, last_socket_error());
  }
  TcpSocket result(static_cast<std::intptr_t>(socket));
  if (timeout_ms > 0) {
    // Set before connecting: on POSIX the send timeout bounds the connect too.
    const auto send_bound = result.set_send_timeout_ms(timeout_ms);
    if (!send_bound) {
      return send_bound.error();
    }
    const auto receive_bound = result.set_receive_timeout_ms(timeout_ms);
    if (!receive_bound) {
      return receive_bound.error();
    }
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  if (::connect(socket, reinterpret_cast<const sockaddr*>(&address), sizeof(address)) != 0) {
    return make_error(ErrorCode::IoError, std::string("connect failed: ") + last_socket_error());
  }
  const int nodelay = 1;
  (void)::setsockopt(socket, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&nodelay),
                     sizeof(nodelay));
  return result;
}

}  // namespace qosfabric
