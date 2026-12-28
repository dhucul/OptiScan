#pragma once
#include "LiteOnMeasurement.h"
#include "ScsiFieldPointer.h"
#include <algorithm>
#include <chrono>
#include <iomanip>
#include <sstream>
#include <thread>

namespace LiteOnReadback {
inline std::string SenseText(BYTE key, BYTE asc, BYTE ascq) {
    std::ostringstream text;
    text << " (" << std::hex << std::uppercase << std::setfill('0')
         << std::setw(2) << int(key) << '/' << std::setw(2) << int(asc)
         << '/' << std::setw(2) << int(ascq) << ')';
    return text.str();
}

// The transport also returns success for NO SENSE and RECOVERED ERROR.
// Residual data is usable only with complete sense for this command.
inline bool AcceptReply(const ScsiCommandSense& sense) {
    return !sense.malformed && (!sense.response || (sense.Current() && sense.key<=1));
}

inline std::string CommandFailure(const ScsiCommandSense& sense) {
    if (sense.malformed) return " returned malformed SCSI sense data.";
    if (!sense.hasCodes) return " failed without usable SCSI sense data.";
    const bool rejected=sense.Rejected() && sense.asc==0x24;
    std::ostringstream message;
    message << (sense.Deferred() ? " deferred error" :
                rejected ? " rejected a command field" :
                sense.Rejected() ? " rejected the opcode" :
                sense.key==2 ? " drive not ready" :
                sense.key==3 ? " medium error" :
                sense.key==6 ? " unit attention" : " failed");
    message << SenseText(sense.key,sense.asc,sense.ascq);
    if (sense.Current() && sense.field.byte>=0) {
        message << (sense.field.command ? ", CDB byte " : ", parameter byte ") << sense.field.byte;
        if (sense.field.bit>=0) message << " bit " << sense.field.bit;
    }
    return message.str()+".";
}

// One validated timestamp origin per scan. The host cursor owns coverage.
// Read() must check the entire transfer and the current drive/medium.
template<class Read>
bool PositionedPacket(LiteOnReadbackState& state, LiteOnPacket& sample, DWORD at, DWORD count,
                      DWORD address, const char* format, Read read) {
    auto invalid=[&](const std::string& why) {
        state.detail=std::string(state.active ? "Scan" : "Trial")+" readback "+
            format+" at LBA "+std::to_string(address)+
            " returned "+std::to_string(sample.bytes)+" bytes. "+why;
        return false;
    };
    for (int attempt=0; attempt<3; ++attempt) {
        if (!read()) return false;
        const auto& p=sample.packet;
        const DWORD frames=(DWORD(p[1])*60+p[2])*75+p[3];
        // A zero timestamp is meaningful only for a request at zero with
        // an established relative origin and nonempty measurement fields.
        if (!frames && (address || state.timeOffset!=0 || !(p[4]|p[5]|p[6]|p[7]))) {
            if (attempt<2) std::this_thread::sleep_for(std::chrono::milliseconds(20));
            continue;
        }
        if (p[1]>99 || p[2]>=60 || p[3]>=75) {
            return invalid("Invalid minute, second or frame in the readback.");
        }
        const auto inside=[&](DWORD offset) {
            return frames>=at+offset && frames-at-offset<count;
        };
        if (state.timeOffset<0) {
            if (inside(0)) state.timeOffset=0;
            else if (inside(150)) state.timeOffset=150;
        }
        if (state.timeOffset<0 || !inside(state.timeOffset)) {
            return invalid("Readback position does not match the interval at LBA "+std::to_string(at)+".");
        }
        sample.lba=at;
        sample.sectors=count;
        sample.reportedLBA=frames-state.timeOffset;
        // A trial can overlap the first interval of a short range. Its
        // position alone cannot prove that the drive supplied a fresh packet.
        const auto& trial=state.trial;
        if (state.active && trial.bytes && sample.reportedLBA==trial.reportedLBA &&
            (address!=trial.lba || std::equal(p.begin()+4,p.begin()+8,trial.packet.begin()+4))) {
            if (attempt<2) continue;
            return invalid("Trial position repeated. Cannot confirm a fresh measurement.");
        }
        // Once the head has demonstrably advanced, a later interval can
        // legitimately revisit the trial LBA with identical counters.
        if (state.active) state.trial={};
        return true;
    }
    return invalid("No usable position after three readbacks.");
}
}
