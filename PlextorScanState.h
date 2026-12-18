#pragma once
#include <array>
#include <cstdint>
#include <deque>

// Only decode fields present in the transfer. Some drives prepend a
// header. Keep ambiguous packets until the advancing address disambiguates
// them, then deliver them in order, including the opening observation.
class PlextorScanState {
public:
    using Packet = std::array<std::uint8_t,32>;
    void Begin(std::uint32_t first, std::uint32_t last) {
        first_ = first;
        last_ = last;
        selected_ = -1;
        candidates_ = 0xf;
        pending_.clear();
    }
    bool Ready() const { return selected_ >= 0 && !pending_.empty(); }
    bool Push(const Packet& packet, unsigned bytes) {
        if (bytes < 11 || bytes > packet.size() || pending_.size() >= 8) return false;
        unsigned advancing = 0;
        for (int i = 0; i < 4; ++i) {
            const unsigned bit = 1u << i;
            if (!(candidates_ & bit)) continue;
            const int off = 2*i;
            if (bytes < unsigned(off + 11)) { candidates_ &= ~bit; continue; }
            const auto at = Address(packet, off);
            if (at < first_ || at > last_ ||
                (!pending_.empty() && at < Address(pending_.back(), off))) {
                candidates_ &= ~bit;
                continue;
            }
            if (!pending_.empty() && at > Address(pending_.front(), off)) advancing |= bit;
        }
        if (!candidates_) return false;
        // A constant prefix is not evidence of progress. If more than one
        // field still advances, refuse to guess which counter is an LBA.
        if (advancing) candidates_ = advancing;
        if ((candidates_ & (candidates_-1)) == 0) {
            for (int i=0; i<4; ++i)
                if (candidates_ == (1u << i)) selected_ = 2*i;
        }
        pending_.push_back(packet);
        return true;
    }
    void Pop(int& c1, int& c2, int& cu, unsigned long& lba, bool& done) {
        const auto& packet = pending_.front();
        const auto* p = packet.data() + selected_;
        lba = Address(packet, selected_);
        c1 = (int(p[4]) << 8) | p[5];
        c2 = (int(p[6]) << 8) | p[7];
        cu = (int(p[8]) << 8) | p[9];
        done = p[10] != 0xff && (p[10] & 3) && lba > 0;
        pending_.pop_front();
    }
private:
    static std::uint32_t Address(const Packet& p, int i) {
        return (std::uint32_t(p[i]) << 24) | (std::uint32_t(p[i+1]) << 16) |
               (std::uint32_t(p[i+2]) << 8) | p[i+3];
    }
    std::uint32_t first_=0, last_=0;
    int selected_=-1;
    unsigned candidates_=0;
    std::deque<Packet> pending_;
};
