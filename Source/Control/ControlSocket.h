// SPDX-License-Identifier: AGPL-3.0-or-later
#pragma once

#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>

namespace OpenTune {

class ControlWakeup;

/**
 * Minimal non-blocking TCP socket for the control API, restricted to the IPv4 loopback address.
 * The server uses it for its listener and accepted connections.
 *
 * Every socket is created non-blocking and is never inherited by child processes. Listeners use
 * exclusive address use on Windows, so no other socket can bind the same port.
 *
 * Threading: a socket belongs to one thread. Only that thread calls its member functions; no other
 * thread closes it, so a handle can never be reused under a concurrent call. The wakeup socket of a
 * ControlWakeup is the single exception: ControlWakeup::signal() may be called from any thread.
 */
class ControlSocket
{
public:
    /** Bit flags returned by poll(). */
    enum PollResult : int {
        readable = 1,
        writable = 2,
        hangUp = 4,
        wakeupReadable = 8
    };
    /** Returned by receive() and send() when the call would block. */
    static constexpr long wouldBlock = -1;
    /** Returned by receive() and send() when the connection failed. */
    static constexpr long failed = -2;

    ControlSocket() = default;
    ~ControlSocket();
    ControlSocket(ControlSocket&& other) noexcept;
    ControlSocket& operator=(ControlSocket&& other) noexcept;
    ControlSocket(const ControlSocket&) = delete;
    ControlSocket& operator=(const ControlSocket&) = delete;

    /** Initialises the platform socket library (WSAStartup on Windows). Every successful call is
        balanced by releaseNetworking(). Thread-safe. */
    static bool acquireNetworking();
    static void releaseNetworking();

    /** Creates a listener bound to the literal address 127.0.0.1 on a port chosen by the operating
        system. On failure returns an invalid socket and sets error (no secrets, no paths). */
    static ControlSocket listenOnLoopback(std::string& error);

    /** Accepts one pending connection of a listener; an invalid socket when none is pending. */
    ControlSocket accept();

    bool isValid() const { return handle_ != invalidHandle; }
    /** The local port, or 0 when unknown. */
    int localPort() const;
    /** True when the peer address is in 127.0.0.0/8. */
    bool peerIsLoopback() const;

    /** Waits up to timeoutMs for the requested conditions. timeoutMs: 0 returns immediately, > 0
        waits at most that many milliseconds, < 0 waits without a deadline. When wakeupSocket is not
        null its readability is polled in the same wait. Returns a combination of PollResult flags
        (hangUp also sets readable; a readable or failed wakeup socket sets wakeupReadable), 0 on
        timeout, or -1 on error. */
    int poll(bool wantRead, bool wantWrite, int timeoutMs, const ControlSocket* wakeupSocket = nullptr) const;

    /** Reads at most size bytes: the count (> 0), 0 when the peer closed its side, wouldBlock or
        failed. */
    long receive(void* buffer, std::size_t size);

    /** Writes at most size bytes: the count (>= 0), wouldBlock or failed. */
    long send(const void* data, std::size_t size);

    /** Ends the sending direction (the peer reads end of stream); receiving stays possible. */
    void shutdownSend();

    /** Closes the socket. Safe to call more than once. */
    void close();

private:
    friend class ControlWakeup;

    static constexpr std::intptr_t invalidHandle = -1;
    explicit ControlSocket(std::intptr_t handle) : handle_(handle) {}

    std::intptr_t handle_ = invalidHandle;
};

/**
 * Loopback wakeup channel for the control threads: a non-blocking IPv4 UDP socket bound to
 * 127.0.0.1 and connected to itself. A waiting thread polls it together with a ControlSocket;
 * any thread wakes that wait with signal().
 *
 * Threading: the waiting thread owns the ControlWakeup and is the only one that calls socket(),
 * drain() and close(). signal() is the only socket operation that may be called from any thread;
 * it never blocks and never throws. signal() and close() are synchronised, so a signal racing with
 * close() never touches a reused handle.
 */
class ControlWakeup
{
public:
    /** Creates the wakeup socket. Requires ControlSocket::acquireNetworking(). On failure returns
        nullptr and sets error (no secrets, no paths). */
    static std::shared_ptr<ControlWakeup> create(std::string& error);
    ~ControlWakeup();

    ControlWakeup(const ControlWakeup&) = delete;
    ControlWakeup& operator=(const ControlWakeup&) = delete;
    ControlWakeup(ControlWakeup&&) = delete;
    ControlWakeup& operator=(ControlWakeup&&) = delete;

    /** Sends one byte to wake the waiting thread. Safe from any thread; ignores a full or closed
        socket. */
    void signal();
    /** Discards all pending wakeup bytes. Called only by the waiting thread. */
    void drain();
    /** Closes the wakeup socket. Idempotent and synchronised with signal(). */
    void close();
    /** The socket to pass to ControlSocket::poll; invalid after close(). */
    const ControlSocket& socket() const { return socket_; }

private:
    ControlWakeup() = default;

    std::mutex mutex_;
    ControlSocket socket_;
};

} // namespace OpenTune
