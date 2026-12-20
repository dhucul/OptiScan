// Experimental LiteOn FE/TE transport. The command roles below match the
// existing implementation. Neither the field mapping nor units are calibrated.
#define NOMINMAX
#include "ScsiDrive.h"
#include "CdScanInterval.h"
#include "LiteOnPacketChecks.h"

namespace {
DWORD ServoAddress(DWORD first, DWORD last) {
    // Sector zero is still read as audio. Only the vendor address must
    // be nonzero, and it must stay inside this interval.
    return first ? first : (last ? 1UL : 0UL);
}

std::string ReadFailures(const BalanceProbeEvidence* evidence, size_t before) {
    std::string text;
    if (!evidence) return text;
    for (size_t i=before; i<evidence->faults.size(); ++i) {
        const auto& f=evidence->faults[i];
        text+=" READ CD at LBA "+std::to_string(f.at);
        if (f.shortTransfer) text+=" short transfer.";
        else if (f.key==0xff) text+=" failed without usable SCSI sense data.";
        else text+=LiteOnReadback::SenseText(f.key,f.asc,f.ascq)+".";
    }
    return text;
}
}

bool ScsiDrive::FeTeReady(const std::function<bool()>& current) {
    const auto stopped=[&] {
        return !IsOpen() || OpenSession()!=m_feTe.session || MonitoredReadStopped();
    };
    if (stopped() || (current && (!current() || stopped()))) {
        m_feTe.detail=g_interrupt.IsInterrupted() ? "Cancelled." : "Drive or disc changed.";
        return false;
    }
    return true;
}

bool ScsiDrive::FeTeCommand(bool init, DWORD address, FeTeSample& reply) {
    reply={};
    BYTE cdb[12]{0xdf,0x08};
    cdb[2]=init ? 0x01 : 0x02;
    if (init) cdb[4]=0x02; // CD mode, followed by the three-byte LBA
    else cdb[3]=0x01;     // readback, followed by the four-byte LBA
    for (int i=0; i<(init ? 3 : 4); ++i) cdb[7-i]=BYTE(address>>(8*i));

    ScsiCommandSense sense;
    const DWORD length=static_cast<DWORD>(reply.packet.size());
    const bool ok=SendSCSIWithDetails(cdb,12,reply.packet.data(),length,sense,true,10,&reply.bytes);
    // GOOD has no sense response. With recovered-error status, require
    // complete current sense before treating residual data as a reply.
    const bool accepted=ok && (!sense.response || sense.Current());
    if (accepted && reply.bytes==length) return true;

    std::ostringstream message;
    message << (m_feTe.confirmed ? "Scan " : "Trial ")
            << (init ? "initialization DF 08 01" : "readback DF 08 02")
            << " at LBA " << address;
    if (accepted) message << " returned " << reply.bytes << " of " << length << " bytes.";
    else message << LiteOnReadback::CommandFailure(sense);
    m_feTe.detail=message.str();
    return false;
}

bool ScsiDrive::FeTeInit(DWORD address, const std::function<bool()>& current) {
    if (!address) {
        m_feTe.detail="No nonzero FE/TE command address in the selected audio interval.";
        return false;
    }
    if (!FeTeReady(current)) return false;
    const std::string phase=m_feTe.confirmed ? "Scan" : "Trial";
    if (!SeekToLBA(address)) {
        m_feTe.detail=phase+" FE/TE seek failed at LBA "+std::to_string(address);
        if (m_lastSeekSenseKey && m_lastSeekSenseKey!=0xff)
            m_feTe.detail+=LiteOnReadback::SenseText(m_lastSeekSenseKey,m_lastSeekASC,m_lastSeekASCQ);
        m_feTe.detail+=".";
        return false;
    }
    if (!FeTeReady(current)) return false;
    const auto before=m_balanceReads ? m_balanceReads->faults.size() : 0;
    if (!LiteOnScanDriveHead(address,1,current)) {
        m_feTe.detail=phase+" FE/TE positioning failed at LBA "+std::to_string(address)+
            "."+ReadFailures(m_balanceReads,before);
        return false;
    }
    FeTeSample init;
    if (!FeTeReady(current) || !FeTeCommand(true,address,init) || !FeTeReady(current)) return false;
    std::this_thread::sleep_for(std::chrono::milliseconds(150));
    return FeTeReady(current);
}

bool ScsiDrive::FeTePacket(DWORD first, DWORD count, FeTeSample& sample,
                           const std::function<bool()>& current) {
    const DWORD address=ServoAddress(first,first+count-1);
    if (!address) {
        m_feTe.detail="No nonzero FE/TE address in the requested interval.";
        return false;
    }
    if (!LiteOnReadback::PositionedPacket(m_feTe,sample,first,count,address,"DF 08 02",[&] {
            return FeTeReady(current) && FeTeCommand(false,address,sample) && FeTeReady(current);
        })) return false;
    // Provisional unsigned BE16 fields. Preserve all raw bytes for validation.
    const auto& p=sample.packet;
    sample.fe=(int(p[4])<<8)|p[5];
    sample.te=(int(p[6])<<8)|p[7];
    return true;
}

bool ScsiDrive::SupportsLiteOnFeTe(DWORD first, DWORD last, const std::function<bool()>& current) {
    if (m_feTe.active || m_jitter.active || m_liteonScanActive) {
        m_feTe.detail="A drive scan is already active.";
        return false;
    }
    m_feTe={};
    m_feTe.session=OpenSession();
    if (first>last || last>=449850 || !last) {
        m_feTe.detail="No valid nonzero FE/TE address in the selected audio range.";
        return false;
    }
    if (!FeTeReady(current)) return false;
    if (!SupportsLiteOnScan(first,last,m_balanceReads,current)) {
        m_feTe.detail="LiteOn quality probe unavailable. No FE/TE command was tested.";
        return false;
    }
    // Use a separate warm-up position and restart at the first interval.
    // No positive or negative capability verdict is cached across scans.
    const DWORD trial=first+(std::min)(last-first,75UL);
    FeTeSample sample;
    if (!FeTeInit(trial,current) || !FeTePacket(trial,1,sample,current)) return false;
    m_feTe.trial=sample;
    m_feTe.confirmed=true;
    return true;
}

bool ScsiDrive::LiteOnFeTeStart(DWORD first, DWORD last, const std::function<bool()>& current) {
    if (m_feTe.active || m_jitter.active || m_liteonScanActive || first>last ||
        last>=449850 || !m_feTe.confirmed) {
        LiteOnFeTeStop();
        m_feTe.detail="A new FE/TE trial and valid audio range are required.";
        return false;
    }
    m_feTe.detail.clear();
    if (!FeTeInit(ServoAddress(first,last),current)) {
        LiteOnFeTeStop();
        return false;
    }
    m_feTe.cursor=first;
    m_feTe.last=last;
    m_feTe.active=true;
    return true;
}

bool ScsiDrive::LiteOnFeTePoll(FeTeSample& sample, bool& done, const std::function<bool()>& current) {
    sample={};
    done=false;
    if (!m_feTe.active) return false;
    const auto interval=CdScanInterval::At(m_feTe.cursor,m_feTe.last);
    if (!interval.sectors || !FeTeReady(current)) {
        LiteOnFeTeStop();
        return false;
    }
    const auto before=m_balanceReads ? m_balanceReads->faults.size() : 0;
    if (!LiteOnScanDriveHead(interval.startLba,interval.sectors,current)) {
        m_feTe.detail="Audio read failed at interval LBA "+std::to_string(interval.startLba)+
            ". Coverage is incomplete."+ReadFailures(m_balanceReads,before);
        LiteOnFeTeStop();
        return false;
    }
    if (!FeTePacket(interval.startLba,interval.sectors,sample,current)) {
        LiteOnFeTeStop();
        return false;
    }
    done=interval.final;
    if (done) {
        m_feTe.active=false;
        m_feTe.cursor=m_feTe.last=0;
    }
    else m_feTe.cursor+=interval.sectors;
    return true;
}

void ScsiDrive::LiteOnFeTeStop() {
    // There is no documented stop command. Keep the failure detail for
    // the workflow but require another trial before restarting.
    auto detail=std::move(m_feTe.detail);
    m_feTe={};
    m_feTe.detail=std::move(detail);
}
