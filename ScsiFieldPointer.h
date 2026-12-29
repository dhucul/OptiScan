#pragma once
#include <cstddef>
#include <string>

// SCSI ILLEGAL REQUEST may identify a field in the command (C/D=1)
// or in the outgoing parameters. Zero is a valid byte offset only with SKSV.
struct ScsiFieldPointer {
    bool command = false;
    int byte = -1, bit = -1;

    static ScsiFieldPointer Decode(const unsigned char* sense, std::size_t size) {
        if (!sense || size < 8) return {};
        const unsigned type = sense[0] & 0x7f;
        const std::size_t declared = 8u + sense[7];
        if (size > declared) size = declared;
        auto decode = [](const unsigned char* p) -> ScsiFieldPointer {
            if (!(p[0] & 0x80)) return {};
            return {bool(p[0] & 0x40), (p[1]<<8) | p[2], (p[0] & 8) ? p[0] & 7 : -1};
        };
        // Deferred errors describe a previous command.
        if (type == 0x70 && size >= 18 && (sense[2]&15) == 5) return decode(sense+15);
        if (type != 0x72 || (sense[1]&15) != 5) return {};
        for (std::size_t at=8; at+2<=size;) {
            const std::size_t length = 2u + sense[at+1];
            if (length > size-at) return {};
            if (sense[at] == 2 && length == 8) return decode(sense+at+4);
            at += length;
        }
        return {};
    }

    std::string DescribeCdCheck() const {
        if (byte < 0) return "drive supplied no field pointer";
        std::string text = std::string(command ? "CDB byte " : "parameter byte ") + std::to_string(byte);
        if (bit >= 0) text += ", bit " + std::to_string(bit);
        if (command) {
            if (byte==1) text += " (mode)";
            if (byte==2) text += " (buffer ID)";
            if (byte>=3 && byte<=5) text += " (buffer offset)";
            if (byte>=6 && byte<=8) text += " (transfer length)";
        } else {
            if (byte>=3 && byte<=6) text += " (start address)";
            if (byte>=11 && byte<=14) text += " (unit size)";
        }
        return text;
    }
};

// Keep the response type with the codes. An error may refer to an earlier
// command, and a missing ASCQ must not be treated as a reported zero.
struct ScsiCommandSense {
    unsigned char response=0, key=0xff, asc=0, ascq=0;
    bool hasCodes=false;
    ScsiFieldPointer field;
    // Preserve diagnostic codes even when a caller must reject the payload
    // as evidence (e.g. a truncated progress descriptor during erasure).
    bool malformed = false;
    int progress = -1;
    bool otherProgress = false;
    // The normal byte count is cleared on failure. Allow callers to
    // distinguish an explicit zero on CHECK CONDITION from unknown data.
    bool reportedZeroTransfer = false;

    bool Current() const { return hasCodes && (response==0x70 || response==0x72); }
    bool Deferred() const { return response==0x71 || response==0x73; }
    bool Rejected() const {
        return Current() && key==5 && (asc==0x20 || asc==0x24) && ascq==0;
    }
    bool BecomingReady() const { return Current() && key==2 && asc==4 && ascq==1; }

    // Fixed-size sense descriptors must match their specified payload size,
    // even when a shorter descriptor fits in the enclosing sense buffer.
    static constexpr bool ValidDescriptorLength(unsigned char type, unsigned char additional) {
        switch (type) {
        case 0x00: // Information
        case 0x01: // Command-specific information
            return additional == 10;
        case 0x02: // Sense-key-specific
        case 0x0a: // Another progress indication
            return additional == 6;
        case 0x03: // Field replaceable unit
        case 0x04: // Stream commands
        case 0x05: // Block commands
            return additional == 2;
        case 0x09: // ATA return
            return additional == 12;
        default:   // Skip other descriptors within the enclosing bounds.
            return true;
        }
    }

    static ScsiCommandSense Decode(const unsigned char* data, std::size_t size) {
        ScsiCommandSense s;
        if (!data || size<8) return s;
        s.response=data[0]&0x7f;
        const std::size_t declared=8u+data[7];
        s.malformed=declared>size;
        if (size>declared) size=declared;
        if (s.response==0x70 || s.response==0x71) {
            s.key=data[2]&15;
            if (size>12) s.asc=data[12];
            if (size>13) { s.ascq=data[13]; s.hasCodes=true; }
            if (size>=16 && (data[15]&0x80)) {
                if (size<18) s.malformed=true;
                else if (s.key==0 || s.key==2) s.progress=(data[16]<<8)|data[17];
            }
        } else if (s.response==0x72 || s.response==0x73) {
            s.key=data[1]&15;
            s.asc=data[2];
            s.ascq=data[3];
            s.hasCodes=true;
            for (std::size_t at=8; at<size;) {
                if (size-at<2) { s.malformed=true; break; }
                const std::size_t length=2u+data[at+1];
                const auto type=data[at];
                if (length>size-at || !ValidDescriptorLength(type, data[at+1])) {
                    s.malformed=true;
                    break;
                }
                if (type==2 && (s.key==0 || s.key==2) && (data[at+4]&0x80))
                    s.progress=(data[at+5]<<8)|data[at+6];
                if (type==0x0a) s.otherProgress=true;
                at+=length;
            }
        }
        s.field=ScsiFieldPointer::Decode(data,size);
        return s;
    }
};
