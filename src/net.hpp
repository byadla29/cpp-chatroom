// net.hpp — thin cross-platform socket wrapper plus the chat wire protocol.
//
// The original version of this project called send()/recv() directly and assumed
// one call transferred one whole message. TCP gives no such guarantee: it is a
// byte stream, so a 200-byte send can arrive as 60 + 140. Everything below exists
// to turn that byte stream back into discrete messages.
//
// Wire format (all integers big-endian / network byte order):
//
//   +-----------------+----------+-------------+-----------+-----------+
//   | payload_len u32 | color u8 | name_len u8 | name[]    | text[]    |
//   +-----------------+----------+-------------+-----------+-----------+
//
//   payload_len counts every byte after itself, so text_len is
//   payload_len - 2 - name_len. A frame is self-delimiting, which means a
//   reader always knows exactly how many bytes to pull off the socket.

#pragma once

#ifdef _WIN32
#ifndef WIN32_LEAN_AND_MEAN
#define WIN32_LEAN_AND_MEAN
#endif
#include <winsock2.h>  // must precede windows.h
#include <ws2tcpip.h>
#include <windows.h>
#else
#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>
#endif

#include <csignal>
#include <cstdint>
#include <cstring>
#include <string>
#include <vector>

namespace chat {

#ifdef _WIN32
using socket_t = SOCKET;
inline constexpr socket_t kInvalidSocket = INVALID_SOCKET;
#else
using socket_t = int;
inline constexpr socket_t kInvalidSocket = -1;
#endif

inline constexpr std::uint8_t kMaxNameLen = 32;
inline constexpr std::uint32_t kMaxTextLen = 1024;
inline constexpr std::uint32_t kMaxPayload = 2 + kMaxNameLen + kMaxTextLen;
inline constexpr int kNumColors = 6;
inline constexpr std::uint16_t kDefaultPort = 8080;

inline constexpr const char* kReset = "\033[0m";
inline constexpr const char* kColors[kNumColors] = {
    "\033[31m", "\033[32m", "\033[33m", "\033[34m", "\033[35m", "\033[36m",
};

// Callers index this with a value that came off the network, so it must be
// bounds-checked rather than trusted.
inline const char* color_for(std::size_t index) {
  return kColors[index % kNumColors];
}

// ---------------------------------------------------------------------------
// Platform shims
// ---------------------------------------------------------------------------

// Winsock needs explicit library init; POSIX does not. Returns false on failure.
inline bool net_startup() {
#ifdef _WIN32
  WSADATA wsa;
  return WSAStartup(MAKEWORD(2, 2), &wsa) == 0;
#else
  return true;
#endif
}

inline void net_cleanup() {
#ifdef _WIN32
  WSACleanup();
#endif
}

inline void close_socket(socket_t s) {
  if (s == kInvalidSocket) return;
#ifdef _WIN32
  closesocket(s);
#else
  ::close(s);
#endif
}

// Half-closes the connection. Used to wake a thread that is parked in recv():
// closing the descriptor outright while another thread reads from it is a
// use-after-free waiting to happen, whereas shutdown() makes recv() return 0.
inline void shutdown_socket(socket_t s) {
  if (s == kInvalidSocket) return;
#ifdef _WIN32
  ::shutdown(s, SD_BOTH);
#else
  ::shutdown(s, SHUT_RDWR);
#endif
}

// Writing to a socket whose peer has vanished raises SIGPIPE on POSIX, and the
// default disposition of SIGPIPE is to kill the process. Linux offers the
// MSG_NOSIGNAL send flag; macOS and the BSDs do not, so both programs must
// suppress the signal explicitly. Verified: without the suppression the process
// exits with status 141 on the second write to a dead peer.
#if defined(MSG_NOSIGNAL)
inline constexpr int kSendFlags = MSG_NOSIGNAL;
#else
inline constexpr int kSendFlags = 0;
#endif

// Process-wide guard. Call once at startup in every program that writes to a
// socket — this is what keeps macOS clients alive when the server disappears.
inline void ignore_sigpipe() {
#ifndef _WIN32
  std::signal(SIGPIPE, SIG_IGN);
#endif
}

// Per-socket guard, the macOS/BSD counterpart to MSG_NOSIGNAL. Belt and braces
// alongside ignore_sigpipe(); a no-op where the option does not exist.
inline void set_nosigpipe(socket_t s) {
#if defined(SO_NOSIGPIPE)
  int on = 1;
  ::setsockopt(s, SOL_SOCKET, SO_NOSIGPIPE, reinterpret_cast<const char*>(&on),
               sizeof(on));
#else
  (void)s;
#endif
}

// ---------------------------------------------------------------------------
// Stream helpers — loop until the full buffer is transferred
// ---------------------------------------------------------------------------

inline bool send_all(socket_t s, const char* buf, std::size_t len) {
  std::size_t sent = 0;
  while (sent < len) {
    const int n = ::send(s, buf + sent, static_cast<int>(len - sent), kSendFlags);
    if (n <= 0) return false;
    sent += static_cast<std::size_t>(n);
  }
  return true;
}

inline bool recv_all(socket_t s, char* buf, std::size_t len) {
  std::size_t got = 0;
  while (got < len) {
    const int n = ::recv(s, buf + got, static_cast<int>(len - got), 0);
    if (n <= 0) return false;  // 0 = orderly shutdown, <0 = error
    got += static_cast<std::size_t>(n);
  }
  return true;
}

// ---------------------------------------------------------------------------
// Messages
// ---------------------------------------------------------------------------

struct Message {
  std::uint8_t color = 0;  // palette index, assigned by the server
  std::string name;        // sender's display name; empty for system notices
  std::string text;
};

inline bool send_message(socket_t s, const Message& msg) {
  std::string name = msg.name.substr(0, kMaxNameLen);
  std::string text = msg.text.substr(0, kMaxTextLen);

  const std::uint32_t payload_len =
      static_cast<std::uint32_t>(2 + name.size() + text.size());

  std::vector<char> frame;
  frame.reserve(4 + payload_len);

  const std::uint32_t net_len = htonl(payload_len);
  frame.insert(frame.end(), reinterpret_cast<const char*>(&net_len),
               reinterpret_cast<const char*>(&net_len) + 4);
  frame.push_back(static_cast<char>(msg.color));
  frame.push_back(static_cast<char>(name.size()));
  frame.insert(frame.end(), name.begin(), name.end());
  frame.insert(frame.end(), text.begin(), text.end());

  return send_all(s, frame.data(), frame.size());
}

// Returns false on disconnect or on a frame that violates the protocol. Length
// fields come from the network, so they are validated before being used to size
// an allocation — otherwise a peer could ask for a 4 GB buffer.
inline bool recv_message(socket_t s, Message& out) {
  std::uint32_t net_len = 0;
  if (!recv_all(s, reinterpret_cast<char*>(&net_len), 4)) return false;

  const std::uint32_t payload_len = ntohl(net_len);
  if (payload_len < 2 || payload_len > kMaxPayload) return false;

  std::vector<char> payload(payload_len);
  if (!recv_all(s, payload.data(), payload_len)) return false;

  const std::uint8_t color = static_cast<std::uint8_t>(payload[0]);
  const std::uint8_t name_len = static_cast<std::uint8_t>(payload[1]);
  if (static_cast<std::uint32_t>(name_len) + 2 > payload_len) return false;

  out.color = color;
  out.name.assign(payload.begin() + 2, payload.begin() + 2 + name_len);
  out.text.assign(payload.begin() + 2 + name_len, payload.end());
  return true;
}

// Strips control characters and trims whitespace. Names arrive from untrusted
// clients and get echoed to every other terminal, so a raw "\033[2J" in a name
// would otherwise let one user clear everyone else's screen.
inline std::string sanitize(const std::string& in, std::size_t max_len) {
  std::string out;
  out.reserve(in.size());
  for (const unsigned char c : in) {
    if (c >= 0x20 && c != 0x7f) out.push_back(static_cast<char>(c));
    if (out.size() >= max_len) break;
  }
  const std::size_t first = out.find_first_not_of(" \t");
  if (first == std::string::npos) return {};
  const std::size_t last = out.find_last_not_of(" \t");
  return out.substr(first, last - first + 1);
}

}  // namespace chat
