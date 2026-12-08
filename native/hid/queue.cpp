// IODataQueue producer on guest memory. Mirrors xnu IODataQueue::enqueue (layout: CONTRACTS.md section 4).
#include <atomic>

#include "hid.h"

namespace hid {

bool queueEnqueue(kern::iokit::UserClientHost& host, uint32_t base, const void* data, uint32_t size,
                  bool* wasEmpty) {
    uint32_t hdr[3];
    if (!host.read(base, hdr, sizeof hdr)) return false;
    const uint32_t queueSize = hdr[0], head = hdr[1], tail = hdr[2];
    const uint32_t entry = size + 4;
    const uint32_t dataBase = base + kQueueHeaderSize;
    if (queueSize > queueDataSize() || head > queueSize || tail > queueSize || entry < size) return false;

    uint32_t at, newTail;
    bool marker = false;
    if (tail >= head) {
        if (tail + entry <= queueSize) {
            at = tail;
            newTail = tail + entry;
        } else if (head > entry) {  // wrap to the start
            at = 0;
            newTail = entry;
            marker = queueSize - tail >= 4;  // size word at old tail makes the reader skip to 0
        } else {
            return false;
        }
    } else if (head - tail > entry) {
        at = tail;
        newTail = tail + entry;
    } else {
        return false;
    }

    if (!host.write(dataBase + at, &size, 4) || !host.write(dataBase + at + 4, data, size)) return false;
    if (marker && !host.write(dataBase + tail, &size, 4)) return false;
    std::atomic_thread_fence(std::memory_order_release);
    if (!host.write(base + 8, &newTail, 4)) return false;
    std::atomic_thread_fence(std::memory_order_seq_cst);

    uint32_t headNow = head;
    host.read(base + 4, &headNow, 4);
    if (wasEmpty) *wasEmpty = (head == tail) || (headNow == tail);
    return true;
}

}  // namespace hid
