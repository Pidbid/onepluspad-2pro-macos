// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once

#include "../NativeMetal/NativeRenderServer.h"
#include "../../../drivers/soc/gpu/DisplayHold.h"
#include <IOKit/IOKitLib.h>
#include <atomic>
#include <pthread.h>

namespace adreno830 {

// Match NativeBridgeMetalFrontend's display thread, not its general Metal
// callers. The kernel's handoff client has no GPU context or address space.
inline bool displayThread() {
    if (!nativeIsRenderServer()) return false;
    static thread_local const bool display = [] {
        char name[64]{};
        pthread_getname_np(pthread_self(), name, sizeof(name));
        return pthread_main_np() || !strncmp(name, "ws_main_thread", 14) ||
               !strncmp(name, "com.apple.coreanimation.display.", 32);
    }();
    return display;
}

class DisplayHandoff {
    io_connect_t client = IO_OBJECT_NULL;
    std::atomic_flag busy = ATOMIC_FLAG_INIT;

    void close() {
        if (client) IOServiceClose(client);
        client = IO_OBJECT_NULL;
    }

    uint64_t call(uint64_t ticket, uint32_t op) {
        const NativeAdrenoAbiDisplayHold in{ticket, op, 0};
        NativeAdrenoAbiDisplayHoldReply out{};
        size_t size = sizeof(out);
        if (IOConnectCallStructMethod(client, 17, &in, sizeof(in), &out, &size) != KERN_SUCCESS ||
            size != sizeof(out) || (ticket && out.ticket != ticket)) {
            // Closing releases this owner's slots, including a take whose
            // reply was lost. Disable deferral for the rest of this device.
            close();
            return 0;
        }
        return out.ticket;
    }

public:
    void open(io_service_t port) {
        if (!nativeIsRenderServer()) return;
        io_connect_t connection = IO_OBJECT_NULL;
        if (IOServiceOpen(port, mach_task_self(), 0x4148, &connection) == KERN_SUCCESS)
            client = connection;
    }
    ~DisplayHandoff() { close(); }

    // One pending handoff across all queues of this device. A busy, absent
    // or saturated handoff leaves the original synchronous submit in charge.
    uint64_t take() {
        if (busy.test_and_set(std::memory_order_acquire)) return 0;
        const uint64_t ticket = client ? call(0, kDisplayHoldOpTakeOrEnd) : 0;
        if (!ticket) busy.clear(std::memory_order_release);
        return ticket;
    }
    void finish(uint64_t ticket, bool submitted) {
        call(ticket, submitted ? kDisplayHoldOpTakeOrEnd : kDisplayHoldOpAbandon);
    }
    // A second display frame must not run ahead of scheduling callbacks.
    // Only the local admission gate stays busy, not the kernel swap.
    void scheduled() { busy.clear(std::memory_order_release); }
};

} // namespace adreno830
