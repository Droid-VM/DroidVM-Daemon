// SPDX-License-Identifier: GPL-3.0-or-later
// Local IPC admission policy used by transport/server.cpp before a client authenticates.
#include "transport/admission.h"
#include "common/wire.h"
#include <iostream>
#include <stdexcept>

using namespace droidvm;
using namespace droidvm::transport;
using namespace std::chrono_literals;
namespace {
constexpr AdmissionLimits limits{};
void require(bool condition, const char* detail) { if (!condition) throw std::runtime_error(detail); }
size_t passed = 0;
template<class Function> void test(const char* name, Function function) {
    function(); ++passed; std::cout << "PASS " << name << '\n';
}
}
int main() {
    try {
        test("unauthenticated connections hold only a few slots and the oldest yields", [] {
            require(limits.unauthenticated > 0 && limits.unauthenticated < limits.clients, "slots reserved for authenticated clients");
            require(admit(limits, 0, 0) == Admit::accept, "first connection accepted");
            require(admit(limits, limits.unauthenticated - 1, limits.unauthenticated - 1) == Admit::accept, "below the pre-auth limit");
            // Idle peers holding every pre-auth slot cannot keep the app out: it evicts the oldest.
            require(admit(limits, limits.unauthenticated, limits.unauthenticated) == Admit::evict, "full pre-auth slots evict");
            require(admit(limits, limits.clients - 1, limits.unauthenticated) == Admit::evict, "pre-auth limit independent of total");
            // A full server: evict a pre-auth connection if there is one, else refuse.
            require(admit(limits, limits.clients, 1) == Admit::evict, "full server evicts a pre-auth connection");
            require(admit(limits, limits.clients, 0) == Admit::refuse, "authenticated clients keep their slots");
            require(admit(limits, limits.clients - 1, 0) == Admit::accept, "authenticated clients may use the rest");
        });
        test("a frame header before auth cannot reserve the shared input budget", [] {
            constexpr size_t budget = 32u << 20;
            require(frame_limit(limits, false, budget) == limits.unauthenticated_frame, "pre-auth frame capped");
            require(limits.unauthenticated_frame >= 1024 && limits.unauthenticated_frame < wire::max_payload, "auth frame fits");
            require(frame_limit(limits, true, budget) == budget, "authenticated frames keep the budget");
            require(frame_limit(limits, false, 100) == 100 && frame_limit(limits, true, 100) == 100, "never above what is left");
            // Every pre-auth connection together reserves only a sliver of the input budget.
            require(limits.unauthenticated * limits.unauthenticated_frame <= budget / 64, "pre-auth input bounded");
        });
        test("a peer that never reads cannot take the shared output budget", [] {
            constexpr size_t per_client = 2u << 20, total = 16u << 20;
            require(output_limit(limits, false, per_client) == limits.unauthenticated_output, "pre-auth output capped");
            require(output_limit(limits, true, per_client) == per_client, "authenticated output unchanged");
            require(limits.unauthenticated * limits.unauthenticated_output <= total / 16, "pre-auth output bounded");
        });
        test("authentication has a deadline that authenticated clients never hit", [] {
            require(!expired(limits, false, 0s) && !expired(limits, false, limits.deadline - 1ms), "within the deadline");
            require(expired(limits, false, limits.deadline) && expired(limits, false, 1h), "deadline closes it");
            require(!expired(limits, true, 24h), "authenticated clients stay");
            require(limits.deadline >= 5s && limits.deadline <= 60s, "deadline leaves the app time to read its token");
        });
        static_assert(admit(AdmissionLimits{}, 0, 0) == Admit::accept);
        std::cout << passed << " IPC admission contract groups passed\n";
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "FAIL " << error.what() << '\n';
        return 1;
    }
}
