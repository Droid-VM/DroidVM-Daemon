// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once
#include <algorithm>
#include <chrono>
#include <cstddef>

namespace droidvm::transport {
// Local IPC admission. Every app on the device can reach the loopback port, but
// only the DroidVM app holds the token, so a connection that has not yet
// authenticated gets a small, short-lived share of the server: a few small
// frames (auth, ping, version), a bounded number of slots, a little output, and
// a deadline to authenticate. Slots, the shared input budget and the shared
// output budget otherwise stay available to authenticated clients.
//
// A full set of unauthenticated slots evicts its oldest member, so connecting
// and staying silent cannot keep the app out: the app authenticates right after
// it connects. A peer that keeps opening connections faster than the app can
// authenticate is a flood this cannot tell from the app (TCP on loopback carries
// no credentials); it only lasts while that peer keeps it up.
struct AdmissionLimits {
    size_t clients = 64;                         // All connections.
    size_t unauthenticated = 8;                  // Of those, not yet authenticated.
    size_t unauthenticated_frame = 4096;         // Largest payload before auth.
    size_t unauthenticated_output = 64u << 10;   // Queued response bytes before auth.
    std::chrono::seconds deadline{10};           // To authenticate after accept.
};
enum class Admit { accept, evict, refuse };
// For a new connection, given the current connections and how many of them have
// not authenticated: accept it, accept it after closing the oldest
// unauthenticated connection, or refuse it because authenticated clients hold
// every slot.
constexpr Admit admit(const AdmissionLimits& limits, size_t clients, size_t unauthenticated) {
    if (unauthenticated >= limits.unauthenticated) return Admit::evict;
    if (clients >= limits.clients) return unauthenticated ? Admit::evict : Admit::refuse;
    return Admit::accept;
}
// Largest payload a client may announce, given the input budget still unreserved.
// Before auth a frame header can no longer reserve up to wire::max_payload.
constexpr size_t frame_limit(const AdmissionLimits& limits, bool authorized, size_t available) {
    return authorized ? available : std::min(available, limits.unauthenticated_frame);
}
// Queued output a client may hold, given the limit for authenticated clients.
constexpr size_t output_limit(const AdmissionLimits& limits, bool authorized, size_t authenticated) {
    return authorized ? authenticated : std::min(authenticated, limits.unauthenticated_output);
}
constexpr bool expired(const AdmissionLimits& limits, bool authorized, std::chrono::steady_clock::duration age) {
    return !authorized && age >= limits.deadline;
}
}
