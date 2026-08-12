// client.cpp — chat room client. One binary for Linux, macOS and Windows.
//
// Two threads: the main thread reads stdin and sends, a receiver thread pulls
// frames off the socket and prints them. Terminal output is serialised so an
// incoming message cannot interleave with the local input prompt.

#include "net.hpp"

#include <atomic>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>

namespace {

std::atomic<bool> g_running{true};
std::mutex g_cout_mtx;

// Erases the current terminal line, prints one message, and redraws the prompt
// so the user's half-typed line is not buried by incoming traffic.
void print_over_prompt(const std::string& line) {
  std::lock_guard<std::mutex> lock(g_cout_mtx);
  std::cout << "\r\033[2K" << line << "\n"
            << chat::kColors[1] << "You: " << chat::kReset << std::flush;
}

void draw_prompt() {
  std::lock_guard<std::mutex> lock(g_cout_mtx);
  std::cout << chat::kColors[1] << "You: " << chat::kReset << std::flush;
}

void receive_loop(chat::socket_t sock) {
  chat::Message msg;
  while (g_running.load()) {
    // Blocks until a full frame arrives. Returning false means the peer closed
    // the connection — the original code hit `continue` here and burned a core
    // spinning on a dead socket.
    if (!chat::recv_message(sock, msg)) break;

    // color came off the wire, so it is taken modulo the palette size rather
    // than used as a raw array index.
    const char* col = chat::color_for(msg.color);
    if (msg.name.empty()) {
      print_over_prompt(std::string(col) + msg.text + chat::kReset);
    } else {
      print_over_prompt(std::string(col) + msg.name + ": " + chat::kReset +
                        msg.text);
    }
  }

  if (g_running.exchange(false)) {
    std::lock_guard<std::mutex> lock(g_cout_mtx);
    std::cout << "\r\033[2K" << "Disconnected from server. Press Enter to quit."
              << std::endl;
  }
}

// Resolves host/port and returns a connected socket, or kInvalidSocket.
// getaddrinfo is used instead of inet_addr so hostnames work and IPv6 comes
// along for free; inet_addr is also deprecated on Windows.
chat::socket_t connect_to(const std::string& host, const std::string& port) {
  addrinfo hints{};
  hints.ai_family = AF_UNSPEC;
  hints.ai_socktype = SOCK_STREAM;

  addrinfo* result = nullptr;
  if (::getaddrinfo(host.c_str(), port.c_str(), &hints, &result) != 0) {
    return chat::kInvalidSocket;
  }

  chat::socket_t sock = chat::kInvalidSocket;
  for (addrinfo* rp = result; rp != nullptr; rp = rp->ai_next) {
    sock = ::socket(rp->ai_family, rp->ai_socktype, rp->ai_protocol);
    if (sock == chat::kInvalidSocket) continue;
    if (::connect(sock, rp->ai_addr, static_cast<int>(rp->ai_addrlen)) == 0) {
      break;
    }
    chat::close_socket(sock);
    sock = chat::kInvalidSocket;
  }

  ::freeaddrinfo(result);
  return sock;
}

// Windows consoles do not interpret ANSI escapes unless asked to.
void enable_ansi_colors() {
#ifdef _WIN32
  HANDLE out = GetStdHandle(STD_OUTPUT_HANDLE);
  DWORD mode = 0;
  if (out != INVALID_HANDLE_VALUE && GetConsoleMode(out, &mode)) {
    SetConsoleMode(out, mode | ENABLE_VIRTUAL_TERMINAL_PROCESSING);
  }
#endif
}

}  // namespace

int main(int argc, char** argv) {
  const std::string host = (argc > 1) ? argv[1] : "127.0.0.1";
  const std::string port =
      (argc > 2) ? argv[2] : std::to_string(chat::kDefaultPort);

  if (!chat::net_startup()) {
    std::cerr << "Failed to initialise sockets.\n";
    return 1;
  }
  // Must happen before the first send. On macOS there is no MSG_NOSIGNAL, so
  // without this the client is killed by SIGPIPE if the server goes away while
  // a message is being written.
  chat::ignore_sigpipe();
  enable_ansi_colors();

  const chat::socket_t sock = connect_to(host, port);
  if (sock == chat::kInvalidSocket) {
    std::cerr << "Could not connect to " << host << ":" << port << "\n";
    chat::net_cleanup();
    return 1;
  }
  chat::set_nosigpipe(sock);

  std::string name;
  while (name.empty()) {
    std::cout << "Enter your name: " << std::flush;
    if (!std::getline(std::cin, name)) {
      chat::close_socket(sock);
      chat::net_cleanup();
      return 0;
    }
    name = chat::sanitize(name, chat::kMaxNameLen);
  }

  // Handshake frame: name only, no body.
  if (!chat::send_message(sock, {0, name, ""})) {
    std::cerr << "Failed to register with the server.\n";
    chat::close_socket(sock);
    chat::net_cleanup();
    return 1;
  }

  std::cout << "Connected to " << host << ":" << port
            << ". Type #exit to leave.\n\n";

  std::thread receiver(receive_loop, sock);
  draw_prompt();

  std::string line;
  while (g_running.load() && std::getline(std::cin, line)) {
    line = chat::sanitize(line, chat::kMaxTextLen);
    if (line == "#exit") break;
    if (line.empty()) {
      draw_prompt();
      continue;
    }
    if (!chat::send_message(sock, {0, "", line})) break;
    draw_prompt();
  }

  g_running.store(false);
  // shutdown() rather than close(): the receiver thread is parked inside recv()
  // on this descriptor, and closing it out from under that thread is undefined.
  // A half-close makes recv() return 0 so the thread exits on its own.
  chat::shutdown_socket(sock);
  if (receiver.joinable()) receiver.join();

  chat::close_socket(sock);
  chat::net_cleanup();
  std::cout << "\nGoodbye.\n";
  return 0;
}
