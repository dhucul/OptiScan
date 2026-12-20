#pragma once

#include "InterruptHandler.h"
#include "MediaIdentity.h"
#include <algorithm>
#include <memory>
#include <thread>
#include <utility>

// The locked CD handle is synchronous. A second open would lose the binding
// to that file object and may itself be denied by the exclusive access lock.
namespace EraseIdentity {
struct Request {
    std::optional<MediaIdentity> identity;
    HANDLE retired = INVALID_HANDLE_VALUE;
    ~Request() {
        // On a timeout the last reference is released only after the synchronous
        // I/O returns. Closing that file object then drops its per-handle locks.
        if (retired != INVALID_HANDLE_VALUE) CloseHandle(retired);
    }
};

// Query must own its inputs and never access the caller's ScsiDrive or stack.
// Cancelling a synchronous request is best effort, so do not block on a join
// or let the next operation unlock or reuse an outstanding request's handle.
template<class Query>
std::optional<MediaIdentity> Read(HANDLE& handle, DWORD budgetMs, Query query) {
    if (handle == INVALID_HANDLE_VALUE || !budgetMs) return std::nullopt;
    const ULONGLONG end = GetTickCount64() + budgetMs;
    auto request = std::make_shared<Request>();
    std::thread worker([request, handle, query = std::move(query)] {
        request->identity = query(handle);
    });

    for (;;) {
        const auto now = GetTickCount64();
        if (now >= end) break;
        const DWORD slice = static_cast<DWORD>((std::min)(end - now, 20ULL));
        const DWORD wait = WaitForSingleObject(worker.native_handle(), slice);
        if (wait == WAIT_OBJECT_0) {
            worker.join();
            if (GetTickCount64() >= end) return std::nullopt;
            return request->identity;
        }
        if (wait != WAIT_TIMEOUT || g_interrupt.IsInterrupted()) break;
    }

    request->retired = std::exchange(handle, INVALID_HANDLE_VALUE);
    CancelSynchronousIo(worker.native_handle());
    worker.detach();
    return std::nullopt;
}
}
