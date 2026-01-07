# Bourse: Multi-Threaded Stock Exchange Server

A concurrent trading server implementing a complete order-matching exchange with real-time trade execution. Built from scratch in C using low-level POSIX threads, synchronization primitives, and BSD sockets.

## Why This Project

This project was born from a deep interest in understanding how concurrent systems actually work at the lowest level. Rather than relying on high-level abstractions, I wanted to wrestle directly with the challenges that operating systems engineers face ie., thread safety, race conditions, deadlock avoidance, and the intricacies of network byte ordering.

The result is a fully functional exchange server that handles multiple simultaneous traders, maintains consistent shared state under concurrent access, and performs real time order while ensuring zero resource leaks and graceful degradation under failure conditions.

## Architecture

```
┌─────────────────────────────────────────────────────────────────────┐
│                         BOURSE SERVER                               │
├─────────────────────────────────────────────────────────────────────┤
│                                                                     │
│   ┌─────────────────────────────────────────────────────────────┐  │
│   │                     MAIN THREAD                              │  │
│   │  • Accept TCP connections via BSD sockets                    │  │
│   │  • Spawn detached pthreads per client                        │  │
│   │  • Signal handling (SIGHUP, SIGPIPE) via sigaction()         │  │
│   └─────────────────────────────────────────────────────────────┘  │
│                              │                                      │
│         ┌────────────────────┼────────────────────┐                │
│         ▼                    ▼                    ▼                │
│   ┌───────────┐        ┌───────────┐        ┌───────────┐         │
│   │  Client   │        │  Client   │        │  Client   │         │
│   │  Thread 1 │        │  Thread 2 │        │  Thread N │         │
│   └─────┬─────┘        └─────┬─────┘        └─────┬─────┘         │
│         │                    │                    │                │
│         └────────────────────┼────────────────────┘                │
│                              ▼                                      │
│   ┌─────────────────────────────────────────────────────────────┐  │
│   │                 SHARED STATE (Mutex-Protected)               │  │
│   │  ┌──────────────┐  ┌──────────────┐  ┌──────────────┐       │  │
│   │  │   EXCHANGE   │  │   TRADERS    │  │   ACCOUNTS   │       │  │
│   │  │ (order book) │  │  (sessions)  │  │  (balances)  │       │  │
│   │  └──────────────┘  └──────────────┘  └──────────────┘       │  │
│   └─────────────────────────────────────────────────────────────┘  │
│                              │                                      │
│                              ▼                                      │
│   ┌─────────────────────────────────────────────────────────────┐  │
│   │                   MATCHMAKER THREAD                          │  │
│   │  • Semaphore-driven wake (sem_wait/sem_post)                 │  │
│   │  • Price-time priority order matching                        │  │
│   │  • Atomic trade execution with fund/inventory transfers      │  │
│   └─────────────────────────────────────────────────────────────┘  │
│                                                                     │
└─────────────────────────────────────────────────────────────────────┘
```

## Low-Level Systems Concepts Implemented

### Thread Management & Lifecycle
- **pthread_create()** with detached threads for automatic resource cleanup
- **pthread_detach()** to prevent zombie threads and memory leaks
- Thread-per-connection model with proper file descriptor handoff
- Careful attention to thread argument passing (heap allocation to avoid stack corruption)

### Synchronization Primitives
- **Mutexes (pthread_mutex_t):** Fine-grained locking with per-object mutexes to maximize concurrency while ensuring atomicity
- **Recursive Mutexes:** Used in trader module to handle self-calls without deadlock (PTHREAD_MUTEX_RECURSIVE attribute)
- **Semaphores (sem_t):** Binary semaphore for matchmaker thread wake-up; counting semaphore pattern for client registry drain
- **Condition Variables:** Implicit via semaphore-based blocking for graceful shutdown synchronization

### Memory Safety & Resource Management
- **Reference Counting:** Manual ref/unref pattern for trader objects shared across order book and client threads prevents use-after-free without garbage collection
- **Deterministic Cleanup:** Ordered module finalization (client_registry → exchange → traders → accounts) to prevent dangling pointers
- **No Memory Leaks:** Careful malloc/free pairing verified with valgrind; all file descriptors properly closed

### Network Programming
- **BSD Sockets API:** socket(), bind(), listen(), accept() for server setup
- **Network Byte Order:** Explicit htons()/htonl()/ntohs()/ntohl() conversions for cross-platform binary protocol
- **Robust I/O:** Handling short reads/writes from read()/write() system calls
- **Connection Lifecycle:** Proper shutdown() with SHUT_RD to signal EOF to client threads

### Signal Handling
- **sigaction()** (not signal()) for well-defined behavior in multithreaded context
- **SIGHUP:** Graceful shutdown close all client connections, wait for threads to drain, finalize modules
- **SIGPIPE:** Ignored (SIG_IGN) to prevent server crash when client disconnects mid-write

## Module Design

| Module | Responsibility | Key Synchronization |
|--------|----------------|---------------------|
| **main.c** | Server initialization, accept loop, signal setup | — |
| **protocol.c** | Binary packet serialization, network byte order | — |
| **client_registry.c** | Track connected FDs, graceful shutdown coordination | Mutex + Semaphore |
| **account.c** | Thread-safe balance/inventory operations | Per-account mutex |
| **trader.c** | Login sessions, reference counting, packet broadcast | Recursive mutex + registry mutex |
| **exchange.c** | Order book, matchmaker thread, trade execution | Exchange mutex + semaphore |
| **server.c** | Client service loop, packet dispatch, login state machine | — |

## Trading Protocol

Custom binary protocol with fixed 12-byte headers:

| Field | Size | Description |
|-------|------|-------------|
| type | 1 byte | Packet type enum |
| size | 2 bytes | Payload length (network order) |
| timestamp_sec | 4 bytes | Seconds (network order) |
| timestamp_nsec | 4 bytes | Nanoseconds (network order) |

**Packet Types:**
- **Client → Server:** LOGIN, STATUS, DEPOSIT, WITHDRAW, ESCROW, RELEASE, BUY, SELL, CANCEL
- **Server → Client (sync):** ACK, NACK
- **Server → Client (async):** BOUGHT, SOLD, POSTED, CANCELED, TRADED

## Order Matching Algorithm

The matchmaker thread implements price-time priority matching:

1. **Find best buy:** Maximum price among pending buy orders
2. **Find best sell:** Minimum price among pending sell orders
3. **Match condition:** min_sell_price ≤ max_buy_price
4. **Trade price:** Closest to last trade price within overlap range (price continuity)
5. **Execution:** Atomic transfer of funds to seller, inventory to buyer, excess refund to buyer
6. **Notification:** BOUGHT to buyer, SOLD to seller, TRADED broadcast to all

## Building & Running

```bash
make            # Release build
make debug      # Debug build with verbose logging
./bin/bourse -p <port>
```

## What I Learned

- **Deadlock is subtle:** Lock ordering matters. Acquiring mutex A then B in one thread while another acquires B then A will deadlock. I learned to establish and document lock hierarchies.
- **Reference counting requires discipline:** Every `trader_ref()` must have a corresponding `trader_unref()`. Missing one causes leaks; extra ones cause use-after-free.
- **Short counts are real:** Network I/O can return fewer bytes than requested. Robust code must loop until all bytes are transferred.
- **Signals and threads don't mix easily:** Using `sigaction()` with proper signal masks is essential for predictable behavior.

## Technologies

- **Language:** C (GNU11 standard)
- **Threading:** POSIX Threads (pthreads)
- **Synchronization:** pthread_mutex_t, sem_t, pthread_cond_t
- **Networking:** BSD Sockets (TCP/IP)
- **Build System:** GNU Make
- **Testing:** Criterion framework, valgrind for memory analysis
