// SPDX-License-Identifier: GPL-3.0-or-later

// IOKit, as the kernel side of IOKitLib sees it: the registry (loaded from
// /System/Library/Caches/idroid/registry.bin, built by tools/fwprep/registry.go), matching,
// properties in binary and XML form, iterators and user-client connections.
#pragma once
#include <atomic>
#include <cstdint>

#include "mig.h"

namespace idroid::iokit {

// Answers an IOKit MIG request (ids 2800..2899) sent to the main port or to an IOKit
// object. Returns false if the routine is not one handled here.
bool serve(mig::Kobj kind, const mig::Request& rq, mig::ReplySpec& out);

// devfs: is `name` ("disk0s1", or "rdisk0s1" for the raw device) the node of a disk in
// the registry (an IOMedia with that BSD name)? Gives its device number.
bool disk_node(const char* name, bool* raw, uint32_t* rdev);

// iokit_user_client_trap(connect, index, p1..p6): a[0] is the connection's name.
uint64_t user_client_trap(const uint64_t* a);

// In a fork's child: the display's swaps are shown by a thread of the parent's.
void reset_after_fork();

// The hang watchdog's (kevent's timer thread): the host's last touch, the last swap shown,
// and how many touches came down since that swap. Milliseconds of the kernel's clock.
extern std::atomic<uint64_t> g_last_touch_ms;
extern std::atomic<uint64_t> g_last_swap_ms;
extern std::atomic<int> g_touches_since_swap;

}  // namespace idroid::iokit
