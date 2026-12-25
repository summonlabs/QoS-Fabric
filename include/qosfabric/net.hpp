// SPDX-License-Identifier: Apache-2.0
// Copyright 2026 Summon Software Labs.
//
// Minimal blocking TCP transport for the publisher protocol.
//
// This is deliberately small: it exists so that capability publication is a
// real framed exchange between real operating-system processes over a real
// socket, not an in-process function call standing in for one. It is loopback
// capable, and it makes no multi-node, multi-switch or fabric-hardware claim.

#ifndef QOSFABRIC_NET_HPP
#define QOSFABRIC_NET_HPP

#include <cstdint>
#include <string>
#include <vector>

#include "qosfabric/error.hpp"
#include "qosfabric/limits.hpp"

namespace qosfabric {

// Initializes the platform socket layer once per process. Idempotent.
Result<void> net_init();

class TcpSocket {
 public:
  TcpSocket() noexcept = default;
  TcpSocket(std::intptr_t handle) noexcept : handle_(handle) {}
  TcpSocket(const TcpSocket&) = delete;
  TcpSocket& operator=(const TcpSocket&) = delete;
  TcpSocket(TcpSocket&& other) noexcept;
  TcpSocket& operator=(TcpSocket&& other) noexcept;
  ~TcpSocket();

  [[nodiscard]] bool valid() const noexcept { return handle_ >= 0; }
  [[nodiscard]] std::intptr_t native() const noexcept { return handle_; }
  void close() noexcept;

  Result<void> send_all(const std::vector<std::uint8_t>& bytes) const;
  Result<std::vector<std::uint8_t>> recv_exact(std::size_t count) const;
  // Reads exactly one framed message straight off the stream, allocating only
  // after the declared length has been checked against the wire budget.
  Result<std::vector<std::uint8_t>> recv_frame() const;
  // Bounds one whole receive (recv_exact or recv_frame), however many pieces
  // the peer sends it in. Zero waits without a bound.
  Result<void> set_receive_timeout_ms(std::uint32_t timeout_ms) const;
  // Bounds how long a send waits for a peer that does not read.
  Result<void> set_send_timeout_ms(std::uint32_t timeout_ms) const;
  // Ends this side of the stream so that the peer still receives everything
  // sent before, and drops what the peer is still sending for at most
  // `timeout_ms`. Closing with unread bytes would discard the last reply.
  void end_stream(std::uint32_t timeout_ms) const noexcept;
  // Ends a receive or send another thread is blocked in. The handle stays
  // open until its owner closes it.
  void interrupt() const noexcept;

 private:
  std::intptr_t handle_{-1};
  mutable std::uint32_t receive_timeout_ms_{0};
};

// Binds and listens on loopback. Port zero selects an ephemeral port.
Result<TcpSocket> listen_loopback(std::uint16_t port, std::uint32_t backlog);
[[nodiscard]] Result<std::uint16_t> local_port(const TcpSocket& socket);
Result<TcpSocket> accept_connection(const TcpSocket& listener);
// The timeout bounds every later receive and send; zero waits without a bound.
Result<TcpSocket> connect_loopback(std::uint16_t port, std::uint32_t timeout_ms);
// Reports the error text of the most recent socket failure on this thread.
[[nodiscard]] std::string last_socket_error();

}  // namespace qosfabric

#endif  // QOSFABRIC_NET_HPP
