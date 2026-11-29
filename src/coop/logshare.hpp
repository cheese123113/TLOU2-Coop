#pragma once

#include <cstddef>
#include <cstdint>

// Log sharing over the co-op connection: while connected, each player's game streams its own
// tlou2-coop.log to the partner, whose game writes it next to its own log as
// tlou2-coop-partner.log -- so both logs of a test are on one PC without passing files around.
// share_log=0 in tlou2-coop.ini stops sending our log (receiving is always on).
//
// The co-op packets are unreliable, so the log goes in numbered chunks (by byte offset) that the
// receiver confirms in order; whatever is not confirmed in time is sent again (go-back-N).
namespace coop::logshare {

    void Tick(float now);                                              // main thread, while connected
    void OnChunk(uint8_t senderSlot, const uint8_t* data, size_t size); // CoopLogChunk from a partner
    void OnAck(uint8_t senderSlot, const uint8_t* data, size_t size);   // CoopLogAck from a partner
    void Reset();                                                      // session start / end
}
