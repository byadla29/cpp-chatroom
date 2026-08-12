// server.cpp — multi-client TCP chat server.
//
// One thread per connected client. Shared state is a single vector of clients
// guarded by one mutex; every read or write of that vector, including the
// broadcast loop, holds the mutex. Sending under the lock briefly serialises
// broadcasts, which is the right trade at this scale: the alternative is
// snapshotting the descriptors and sending outside the lock, where a client
// thread can close a descriptor between the snapshot and the send and a newly
// accepted connection can reuse the number.

#include "net.hpp"

#include <atomic>
#include <chrono>
#include <csignal>
#include <cstdlib>
#include <iostream>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace {

struct Client {
  int id = 0;
  std::string name;
  chat::socket_t sock = chat::kInvalidSocket;
};

std::mutex g_clients_mtx;
std::vector<Client> g_clients;

std::mutex g_cout_mtx;
std::atomic<bool> g_running{true};
std::atomic<int> g_live_threads{0};
std::atomic<chat::socket_t> g_listener{chat::kInvalidSocket};

void log_line(const std::string& text) {
  std::lock_guard<std::mutex> lock(g_cout_mtx);
  std::cout << text << std::endl;
}

// Fans a message out to every client except the sender.
void broadcast(const chat::Message& msg, int except_id) {
  std::lock_guard<std::mutex> lock(g_clients_mtx);
  for (const Client& c : g_clients) {
    if (c.id != except_id) chat::send_message(c.sock, msg);
  }
}

void add_client(const Client& c) {
  std::lock_guard<std::mutex> lock(g_clients_mtx);
  g_clients.push_back(c);
}

void set_name(int id, const std::string& name) {
  std::lock_guard<std::mutex> lock(g_clients_mtx);
  for (Client& c : g_clients) {
    if (c.id == id) {
      c.name = name;
      return;
    }
  }
}

void remove_client(int id) {
  std::lock_guard<std::mutex> lock(g_clients_mtx);
  for (auto it = g_clients.begin(); it != g_clients.end(); ++it) {
    if (it->id == id) {
      g_clients.erase(it);
      return;
    }
  }
}

void close_all_clients() {
  std::lock_guard<std::mutex> lock(g_clients_mtx);
  for (const Client& c : g_clients) chat::shutdown_socket(c.sock);
}

// Runs on its own detached thread for the lifetime of one connection.
void handle_client(chat::socket_t sock, int id) {
  ++g_live_threads;
  // The palette has six entries and ids grow without bound, so the index must
  // wrap. Indexing kColors[id] directly was an out-of-bounds read from client
  // number seven onward.
  const std::uint8_t color = static_cast<std::uint8_t>(id % chat::kNumColors);
  const char* col = chat::color_for(color);

  // Handshake: the first frame carries the display name.
  chat::Message hello;
  if (!chat::recv_message(sock, hello)) {
    chat::close_socket(sock);
    remove_client(id);
    --g_live_threads;
    return;
  }

  std::string name = chat::sanitize(hello.name, chat::kMaxNameLen);
  if (name.empty()) name = "Anonymous";
  set_name(id, name);

  const std::string joined = name + " has joined";
  log_line(col + joined + chat::kReset);
  broadcast({color, "", joined}, id);

  chat::Message in;
  while (g_running.load()) {
    if (!chat::recv_message(sock, in)) break;  // peer closed or protocol error

    const std::string text = chat::sanitize(in.text, chat::kMaxTextLen);
    if (text == "#exit") break;
    if (text.empty()) continue;

    log_line(col + name + ": " + chat::kReset + text);
    broadcast({color, name, text}, id);
  }

  const std::string left = name + " has left";
  remove_client(id);  // drop from the roster before announcing
  chat::close_socket(sock);
  log_line(col + left + chat::kReset);
  broadcast({color, "", left}, id);

  --g_live_threads;
}

// Unblocks accept() so main() can fall out of its loop.
extern "C" void on_signal(int) {
  g_running.store(false);
  chat::shutdown_socket(g_listener.load());
  chat::close_socket(g_listener.load());
  g_listener.store(chat::kInvalidSocket);
}

}  // namespace

int main(int argc, char** argv) {
  std::uint16_t port = chat::kDefaultPort;
  if (argc > 1) {
    const int parsed = std::atoi(argv[1]);
    if (parsed <= 0 || parsed > 65535) {
      std::cerr << "Usage: chat-server [port]\n";
      return 1;
    }
    port = static_cast<std::uint16_t>(parsed);
  }

  if (!chat::net_startup()) {
    std::cerr << "Failed to initialise sockets.\n";
    return 1;
  }
  chat::ignore_sigpipe();  // a dead peer must not kill the process
  std::signal(SIGINT, on_signal);

  const chat::socket_t listener = ::socket(AF_INET, SOCK_STREAM, 0);
  if (listener == chat::kInvalidSocket) {
    std::cerr << "Socket creation failed.\n";
    chat::net_cleanup();
    return 1;
  }
  g_listener.store(listener);

  // Without SO_REUSEADDR the port sits in TIME_WAIT after a restart and bind()
  // fails with "address already in use" for up to a couple of minutes.
  int reuse = 1;
  ::setsockopt(listener, SOL_SOCKET, SO_REUSEADDR,
               reinterpret_cast<const char*>(&reuse), sizeof(reuse));

  sockaddr_in addr{};
  addr.sin_family = AF_INET;
  addr.sin_addr.s_addr = htonl(INADDR_ANY);
  addr.sin_port = htons(port);

  if (::bind(listener, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
    std::cerr << "Bind to port " << port << " failed.\n";
    chat::close_socket(listener);
    chat::net_cleanup();
    return 1;
  }

  if (::listen(listener, SOMAXCONN) < 0) {
    std::cerr << "Listen failed.\n";
    chat::close_socket(listener);
    chat::net_cleanup();
    return 1;
  }

  std::cout << chat::kColors[5]
            << "\n\t====== Chat room listening on port " << port << " ======\n"
            << chat::kReset << "\tPress Ctrl+C to shut down.\n"
            << std::endl;

  int next_id = 0;
  while (g_running.load()) {
    sockaddr_in peer{};
#ifdef _WIN32
    int peer_len = sizeof(peer);
#else
    socklen_t peer_len = sizeof(peer);
#endif
    const chat::socket_t sock =
        ::accept(listener, reinterpret_cast<sockaddr*>(&peer), &peer_len);
    if (sock == chat::kInvalidSocket) {
      if (!g_running.load()) break;  // shut down via signal
      continue;
    }

    chat::set_nosigpipe(sock);
    const int id = ++next_id;
    add_client({id, "Anonymous", sock});
    // Detached rather than joined: a thread that erased its own entry from a
    // vector of std::thread was destroying the thread object it was running on.
    std::thread(handle_client, sock, id).detach();
  }

  std::cout << "\nShutting down..." << std::endl;
  close_all_clients();

  // Give client threads a moment to unwind before the process exits.
  for (int i = 0; i < 40 && g_live_threads.load() > 0; ++i) {
    std::this_thread::sleep_for(std::chrono::milliseconds(50));
  }

  chat::close_socket(g_listener.load());
  chat::net_cleanup();
  return 0;
}
