![](libgilberta-banner.png)
![Build](https://github.com/Alex9932/libgilberta/actions/workflows/build.yml/badge.svg)
![License](https://img.shields.io/badge/license-MIT-yellow)

# 🚀 Gilberta – Real-time Communication Library

**Gilberta** is a lightweight C library for real-time data exchange between applications.  
It provides a simple non‑blocking API over UDP with priority channels, delivery control (reliable/retransmission/ordering), and a clean event‑driven model.
Gilberta does not create background networking threads. Call `glb_tick()` from your own main loop and retrieve the resulting events with `glb_pollevent()`.

## 🎯 Why "Gilberta"?

In Arknights: Endfield, Gilberta is a Messenger from Rhodes Island assigned to Endfield Industries. She makes sure nothing gets lost in transit. Sounds familiar? That's exactly what this library does — but for UDP packets.
Also, she's a 6★ operator. This library aims to be 6★ too. No promises though.

## 🤔 Why another RUDP?

ENet is good, RakNet is heavy, and writing your own wheel is a tradition. Gilberta is an attempt to create a minimal but full-featured RUDP library with a clear API and no magic. No hidden threads, no callback spaghetti — just an event queue and your game loop.

## ✨ Features

- Simple non‑blocking API (send, poll, connect, close).
- Cross‑platform: Windows (MSVC), Linux, macOS (POSIX).
- Little‑endian architectures only (x86/x86‑64, ARM/ARM64, RISC‑V). No big‑endian support.
- Channel‑based messaging with priority levels (last one is not implemented yet).
- IPv4 and IPv6 (with dual-stack server) support.
- UDP transport with control flags (SYN/ACK/FIN/RST/PING).
- Reliable Ordered delivery using Selective Repeat (retransmission and in-order delivery).
- Unreliable Sequenced delivery (newer packets supersede older ones).
- Unreliable Unordered delivery (UDP datagrams without retransmission or ordering).
- Event polling with `glb_pollevent()`.
- Cryptographically secure random identifiers and sequence numbers.
- RTT measurement and connection statistics.
- Optional custom memory allocator and logging hooks.

### Current status

Gilberta is under active development. The public API and wire protocol may change.

- Reliable Ordered channels use Selective Repeat with a 32-packet transmission and receive window.
- Unreliable channels do not use retransmission.
- Reliable Unordered delivery is declared in the API but is not supported yet.
- Channel priority values are part of the configuration API, but priority-based scheduling is not implemented yet.
- Channel configuration is local: both peers must use the same number of channels and the same channel modes in the same order. Channel configuration is not negotiated during the handshake.
- The protocol header uses host byte order. Only little-endian hosts are supported.

## 🌐 Network Configuration

Network mode is selected through the `flags` field of `glbcfg_t`.

| Flag | Description |
|------|-------------|
| `GLB_FLAG_NETWORK_V4` | Use IPv4 |
| `GLB_FLAG_NETWORK_V6` | Use IPv6 |
| `GLB_FLAG_NETWORK_MIXED` | Use IPv4 and IPv6 (server mode) |
| `GLB_FLAG_BIND_PORT` | Server mode: bind to the configured port |

If neither `GLB_FLAG_NETWORK_V4` nor `GLB_FLAG_NETWORK_V6` is specified, IPv4 is used by default.
A client uses one address family at a time. A server can use `GLB_FLAG_NETWORK_MIXED` to create and bind both sockets.

The `ip` field must contain an address literal matching the selected family:
- IPv4 example: `"192.0.2.10"`
- IPv6 example: `"2001:db8::10"`
- For a server listening on all interfaces, set `ip = NULL`. In mixed mode, use `NULL` so both sockets bind to their respective wildcard addresses.

### IPv6 client configuration

The following is the network-specific part of a client configuration:

```c
glbcfg_t cfg = {
    .ip = "2001:db8::10",
    .port = 8080,
    .flags = GLB_FLAG_NETWORK_V6,
    // Set the remaining configuration fields as usual.
};
```

### Dual-stack server configuration

```c
glbcfg_t cfg = {
    .ip = NULL,
    .port = 8080,
    .flags = GLB_FLAG_BIND_PORT | GLB_FLAG_NETWORK_MIXED,
    // Set the remaining configuration fields as usual.
};
```

## 📡 Channels and Delivery Modes

Gilberta uses logical channels to separate application data streams.
Each channel has an independent delivery mode and priority setting.

Channel IDs correspond to their positions in the `channels` configuration array.

### Delivery modes

| Mode | Flag | Reliability | Ordering |
|------|------|-------------|----------|
| Reliable Ordered | `GLB_CHANNEL_FLAG_RELIABLE_ORDERED` | Yes | Yes |
| Unreliable Sequenced | `GLB_CHANNEL_FLAG_UNRELIABLE_SEQUENCED` | No | Newest packets only |
| Unreliable Unordered | `GLB_CHANNEL_FLAG_UNRELIABLE_UNORDERED` | No | No |

#### Reliable Ordered

Provides reliable delivery with retransmission and in-order delivery.

Gilberta uses Selective Repeat (SR): multiple packets can be in flight, and individually acknowledged packets do not need to be retransmitted.

Each reliable channel maintains its own transmission and receive windows. The current window capacity is 32 packets.

#### Unreliable Sequenced

Provides delivery without retransmission.

Packets are accepted only if their sequence number is newer than the latest accepted packet. Older or reordered packets are discarded.

This mode is useful for data where fresh information is more important than receiving every update, such as player position or periodic state updates.

#### Unreliable Unordered

Provides basic UDP datagram delivery.

No retransmission, ordering, or duplicate suppression is performed. Packets may be lost, duplicated, or delivered out of order.

This mode is suitable for application data that handles these conditions itself.

> **Note:** `GLB_CHANNEL_FLAG_RELIABLE_UNORDERED` is declared but not
> supported yet. Configurations using this mode are rejected by `glb_create()`.

## 📦 Protocol Header

| Field          | Type      | Description |
|----------------|-----------|-------------|
| `magic`        | uint16_t  | Gilberta packet identifier |
| `payload_len`  | uint16_t  | Payload length |
| `version`      | uint8_t   | Protocol version |
| `channel_id`   | uint8_t   | Channel ID (0–255) |
| `chan_flags`   | uint8_t   | Reserved (must be 0) |
| `ctrlflags`    | uint8_t   | SYN / ACK / PING / FIN / RST |
| `client_gen`   | uint16_t  | Generation counter (default 0) |
| `client_id`    | uint16_t  | Client ID (0xFFFF for initiation) |
| `checksum`     | uint16_t  | CRC16 Modbus of data (0xFFFF if no data) |
| `wnd`          | uint16_t  | Reserved; currently unused (Planned: window size for flow control) |
| `seq`          | uint32_t  | Sequence number |
| `ack`          | uint32_t  | Acknowledgment number |
| `ack_bits`     | uint32_t  | Selective acknowledgment bitmap |
> ⚠️ **Endianness:** all multi-byte header fields are transmitted in host byte order
> with no conversion. Gilberta currently supports **little-endian hosts only**
> (x86/x86-64, ARM/ARM64, RISC-V). Communication between little-endian and
> big-endian machines (e.g. s390x, classic PowerPC/SPARC) is **not supported**
> and will corrupt packets silently.

## ⚙️ Building

This project uses [Premake5](https://premake.github.io/) to generate build files.

### 1. Install Premake5

- **Windows**: download `premake5.exe` and add it to your `PATH`.
- **Linux / macOS**: use your package manager or download the binary.

### 2. Generate project files

From the project root:

```bash
premake5 gmake2      # Makefile (Linux/macOS)
premake5 vs2026      # Visual Studio 2026 (Windows)
premake5 xcode4      # Xcode (macOS)
```

### 3. Build

- **Makefile**: run `make`
- **Visual Studio**: open the generated `.sln` and build.
- **Xcode**: open the project and build.

## 🔌 Integration into Other Projects

Gilberta can be integrated into existing Premake5-based projects as a Git submodule.

### 1. Add Gilberta as a Git submodule

From your project root:

```bash
git submodule add https://github.com/Alex9932/libgilberta.git external/libgilberta
git submodule update --init --recursive
```

### 2. Include the Gilberta build script

In your project's `premake5.lua`, include the `libgilberta.lua` script:

```lua
include "external/libgilberta/libgilberta.lua"
```

This registers the Gilberta project in your Premake workspace and allows your project to reference it as a dependency.

### 3. Link against Gilberta

Add Gilberta to the dependencies of your project:

```lua
links {
    "libgilberta"
}
```

Make sure the include and link paths match your submodule location and workspace configuration.

**Note:** Gilberta is included as a submodule, so the repository is pinned to a specific commit. To update it, pull the desired changes inside the submodule and commit the updated submodule reference in your project.


## 💻 Basic Usage

### Server example

```c
#include <libgilberta.h>
#include <stdio.h>

int main() {
    glbchan_t channel = {
        .priority = 0,                                // highest priority (not implemented yet)
        .flags    = GLB_CHANNEL_FLAG_RELIABLE_ORDERED // reliable delivery
    };

    glbcfg_t cfg = {
        .ip = NULL,                  // server mode
        .port = 8080,                // listen on port 8080
        .flags = GLB_FLAG_BIND_PORT, // bind to port
        .channel_count = 1,          // one channel
        .eventqueue_length = 64,     // event queue size
        .max_connections = 16,       // max clients
        .alloc = NULL,               // use malloc/free
        .log = NULL,                 // default log callback
        .channels = &channel         // channel params
    };

    char buffer[1024] = {0};
    glbrecvinfo_t recvinfo = {
        .buffer = buffer,
        .buflen = 1024
    };

    glbctx_t* ctx = glb_create(&cfg);
    if (!ctx) return 1;
    while(1) {
        glb_tick(ctx);
        glbevent_t ev;
        while (glb_pollevent(ctx, &ev) == GLB_SUCCESS) {
            switch (ev.type) {
                case GLB_EVENT_CONNECT:
                    puts("New connection");
                    break;
                case GLB_EVENT_RECEIVE:
                    recvinfo.con = ev.receive.connection;
                    recvinfo.channel_id = ev.receive.channel;
                    if (glb_popdata(ctx, &recvinfo) == GLB_SUCCESS) {
                        printf("Received %zu bytes\n", recvinfo.datalen);
                    } else {
                        printf("Failed to pop data!");
                    }
                    break;
                case GLB_EVENT_DISCONNECT:
                    puts("Disconnected");
                    break;
                default: break;
            }
        }
    }

    glb_destroy(ctx);
    return 0;
}
```

### Client example

```c
#include <libgilberta.h>
#include <string.h>

int main() {
    glbchan_t channel = {
        .priority = 0,                                // highest priority (not implemented yet)
        .flags    = GLB_CHANNEL_FLAG_RELIABLE_ORDERED // reliable delivery
    };

    glbcfg_t cfg = {
        .ip = "127.0.0.1",           // connect to localhost
        .port = 8080,                // server port
        .flags = 0,                  // client mode
        .channel_count = 1,          // one channel
        .eventqueue_length = 64,     // event queue size
        .max_connections = 16,       // max clients
        .alloc = NULL,               // use malloc/free
        .log = NULL,                 // default log callback
        .channels = &channel         // channel params
    };

    glbctx_t* ctx = glb_create(&cfg);
    if (!ctx) return 1;
    if (glb_connect(ctx) != 0) { glb_destroy(ctx); return 1; }

    const char* msg = "Hello, Gilberta!";
    glbsendinfo_t info = {
        .data = msg,
        .len = strlen(msg) + 1,
        .con = NULL,
        .channel_id = 0
    };
    

    // poll events...
    glbevent_t ev;
    int running = 1;
    
    while(running) {
        glb_tick(ctx);
        while (glb_pollevent(ctx, &ev) == GLB_SUCCESS) {

            // Wait for GLB_EVENT_CONNECT before sending
            if (ev.type == GLB_EVENT_CONNECT) {
                info.con = ev.connect.connection;
                glb_send(ctx, &info);
                break;
            }
            if (ev.type == GLB_EVENT_DISCONNECT) {
                running = 0;
                break;
            }
        }
    }

    glb_destroy(ctx);
    return 0;
}
```

## 📬 Events and Connection Management

Call `glb_tick(ctx)` regularly from your application's main loop, then drain the event queue with `glb_pollevent()`.

| Event | Meaning |
|-------|---------|
| `GLB_EVENT_CONNECT` | A connection has been established |
| `GLB_EVENT_DISCONNECT` | A connection has been closed; inspect `ev.disconnect.reason` |
| `GLB_EVENT_RECEIVE` | Data is available; retrieve it with `glb_popdata()` |
| `GLB_EVENT_MIGRATION` | The peer address associated with a connection has changed |
| `GLB_EVENT_STALLED` | A reliable channel did not receive an ACK; inspect `ev.stalled` |
| `GLB_EVENT_ERROR` | An error event (reserved for further use) |

## 🧪 More Examples
Check out the `src/test/` directory for ready-to-run examples:
- **`echo.c`** — minimal echo test to verify the setup
- **`msg.c`** — simple chat-like application

## 📚 API Overview

The public API is declared in `include/libgilberta.h`. The header contains Doxygen-style comments.
Key functions:

| Function | Description |
|----------|-------------|
| `glb_create()` / `glb_destroy()` | Create and destroy a library context |
| `glb_connect()` | Initiate a connection (client mode) |
| `glb_close()` | Close a connection |
| `glb_send()` | Enqueue data for sending |
| `glb_tick()` | Process network I/O, retransmissions and timeouts |
| `glb_pollevent()` | Retrieve the next event from the event queue |
| `glb_popdata()` | Retrieve received message data |
| `glb_getconinfo()` | Get peer address and connection statistics |
| `glb_geterror()` / `glb_getstring()` | Retrieve error information and its description |

## 📜 License

**MIT** – see the `LICENSE` file.

## 👤 Author

**Alex9932** – 2026

## 🤝 Contributing

Issues and pull requests are welcome on [GitHub](https://github.com/Alex9932/libgilberta).

## 🙏 Acknowledgments

- The developers of *Arknights: Endfield* — for the character who inspired the library's name.
- [Premake](https://premake.github.io/) for build system generation.
- The event-driven API design was inspired by SDL/Enet.