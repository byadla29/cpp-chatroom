# Terminal Chat Room

A multi-client chat room in C++17 built directly on BSD sockets — no networking
library, no framework. A single server process handles any number of concurrent
clients, each on its own thread, and relays messages between them in real time.

Runs on Linux, macOS and Windows from one source tree.

<!-- Record a terminal session (asciinema, ttygif, or a plain screen capture)
     with the server and two or three clients side by side, and drop it here.
     This is the first thing anyone looks at. -->
![demo](docs/demo.gif)

## Features

- Concurrent clients, one thread per connection, coordinated with `std::mutex`
  and `std::atomic`
- Length-prefixed binary framing, so messages survive TCP's stream semantics
  and partial reads
- Per-user colour assignment via ANSI escapes, including Windows consoles
- Join / leave notifications broadcast to the room
- Graceful shutdown on Ctrl+C — clients are disconnected cleanly rather than
  dropped
- Input validation on every field that arrives from the network
- Cross-platform: one `client.cpp` and one `server.cpp`, with the POSIX/Winsock
  differences isolated in `net.hpp`

## Build

Requires CMake 3.15+ and a C++17 compiler.

```bash
cmake -B build -DCMAKE_BUILD_TYPE=Release
cmake --build build
```

Binaries land in `build/` (or `build/Release/` on MSVC).

<details>
<summary>macOS</summary>

Apple's clang and the CMake build work as-is; `Xcode command line tools` supply
the compiler:

```bash
xcode-select --install          # if you don't already have clang
brew install cmake              # or build directly with the commands below
cmake -B build -DCMAKE_BUILD_TYPE=Release && cmake --build build
```

Without CMake:

```bash
clang++ -std=c++17 -O2 -Isrc src/server.cpp -o chat-server
clang++ -std=c++17 -O2 -Isrc src/client.cpp -o chat-client
```

macOS has no `MSG_NOSIGNAL`, so both programs suppress `SIGPIPE` explicitly and
set `SO_NOSIGPIPE` per socket — see [Design notes](#design-notes). The first
run may prompt for permission to accept incoming network connections.
</details>

<details>
<summary>Without CMake (Linux)</summary>

```bash
g++ -std=c++17 -O2 -Isrc src/server.cpp -o chat-server -pthread
g++ -std=c++17 -O2 -Isrc src/client.cpp -o chat-client -pthread
```
</details>

## Run

Start the server (defaults to port 8080):

```bash
./build/chat-server 8080
```

Then start a client per terminal:

```bash
./build/chat-client 127.0.0.1 8080
```

The client accepts a hostname or an IP, so `./chat-client my-server.local 8080`
works too. Type `#exit` to leave; Ctrl+C on the server shuts the room down.

## Protocol

TCP is a byte stream, not a message stream: one `send()` of 200 bytes may arrive
as a 60-byte read followed by a 140-byte read, and two sends may arrive as one.
Every frame is therefore length-prefixed and self-delimiting.

```
+-----------------+----------+-------------+--------+--------+
| payload_len u32 | color u8 | name_len u8 | name[] | text[] |
+-----------------+----------+-------------+--------+--------+
```

`payload_len` counts every byte after itself and is big-endian, so the wire
format does not depend on the host's byte order. `text_len` is implied:
`payload_len - 2 - name_len`. Reads loop until the full frame is in hand.

The first frame a client sends is a handshake carrying its name. Frames with an
empty `name` are system notices ("alice has joined") rather than user messages.

## Design notes

**Locking.** All shared state is one `std::vector<Client>` behind one mutex.
The broadcast loop sends while holding that mutex. The faster alternative —
copying the socket descriptors, releasing the lock, then sending — introduces a
window where a client thread can close a descriptor and a newly accepted
connection can be assigned the same number, so the broadcast writes to the wrong
client. At this scale the simple version is also the correct one.

**Thread lifetime.** Client threads are detached and tracked with an atomic
counter. Storing `std::thread` objects in the client vector meant each thread
eventually erased the object it was itself running on.

**Waking a blocked reader.** To stop a thread parked in `recv()`, the code calls
`shutdown()` on the socket, not `close()`. Closing a descriptor while another
thread reads from it is undefined behaviour and can silently redirect the read
to whatever reuses that number; `shutdown()` makes `recv()` return 0 so the
thread unwinds on its own.

**Untrusted input.** Length fields are validated before they size an allocation,
and names and message bodies are stripped of control characters. Without that,
one client could send `\033[2J` as a display name and clear every other user's
terminal, since names are echoed to the whole room.

**Signals, and why macOS differs.** Writing to a socket whose peer has vanished
raises `SIGPIPE`, whose default disposition is to terminate the process. Linux
offers a per-call `MSG_NOSIGNAL` send flag; macOS and the BSDs do not. Relying
on the flag alone therefore produces a program that is well behaved on Linux and
dies on a Mac the moment the other end disappears mid-write. Both programs
ignore `SIGPIPE` process-wide at startup and set `SO_NOSIGPIPE` on each socket
where the platform has it.

## Verification

Both binaries build clean under `-Wall -Wextra -Wpedantic`. Beyond the manual
smoke test, the code was checked with:

- **ThreadSanitizer**, 9 concurrent clients joining, chatting and leaving —
  zero race reports. Nine clients also exercises the six-entry colour palette
  wrap.
- **AddressSanitizer + UndefinedBehaviorSanitizer**, driven by a script sending
  malformed frames: a 4 GB length prefix, a payload shorter than its own header,
  a `name_len` that overruns the payload, a frame truncated mid-body, and an
  ANSI escape embedded in a name. All rejected, no errors, no leaks.
- **Abrupt server death** with a client connected: the client detects the drop,
  reports it and consumes no CPU while doing so. Repeated with the client
  actively sending — it exits 0 rather than being killed by `SIGPIPE`.

CI builds every push on Ubuntu, macOS and Windows.

## Project layout

```
src/net.hpp      cross-platform socket shims + framing and validation
src/server.cpp   accept loop, client registry, broadcast
src/client.cpp   sender (main thread) + receiver (worker thread)
```

## Possible next steps

- Private messages (`@name hello`) and a `#who` command
- Replace thread-per-client with `epoll`/`kqueue`/IOCP to scale past a few
  hundred connections
- TLS via OpenSSL
- Chat history persistence

## License

MIT — see [LICENSE](LICENSE).
