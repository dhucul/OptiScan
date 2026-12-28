// Experimental LiteOn jitter readbacks. See docs/scsi-quality-scan-commands.md.
// The 80h readback uses its own addressed 16-byte packet, never an init.
// Position checks are mandatory even when a device accepts these commands.
#define NOMINMAX
#include "ScsiDrive.h"
#include "CdScanInterval.h"
#include "LiteOnPacketChecks.h"
using LiteOnReadback::SenseText;

bool ScsiDrive::JitterReady(const std::function<bool()>& current) {
    const auto stopped=[&] { return !IsOpen() || OpenSession()!=m_jitter.session || MonitoredReadStopped(); };
    if (stopped() || (current && (!current() || stopped()))) {
        m_jitter.detail = g_interrupt.IsInterrupted() ? "Cancelled." : "Drive or disc changed.";
        return false;
    }
    return true;
}

bool ScsiDrive::JitterCommand(BYTE variant, DWORD at, JitterSample& sample, bool& rejected) {
    sample = {};
    rejected = false;
    BYTE cdb[12]{0xdf,0x1b,variant};
    if (variant != 0xa1) {
        for (int i=0; i<4; ++i) cdb[7-i]=BYTE(at>>(8*i));
    }
    const DWORD length = variant==0x80 ? 16 : 12;
    ScsiCommandSense sense;
    const bool ok = SendSCSIWithDetails(cdb,12,sample.packet.data(),length,sense,true,10,&sample.bytes);
    const bool accepted=ok && LiteOnReadback::AcceptReply(sense);
    if (accepted && sample.bytes==length) return true;

    std::ostringstream message;
    message << (variant==0xa1 ? "Initialization" : "Readback") << " DF 1B "
            << std::hex << std::uppercase << int(variant) << std::dec
            << (variant==0xa1 ? " after seek to LBA " : " at LBA ") << at;
    if (accepted) message << " returned " << sample.bytes << " of " << length << " bytes.";
    else {
        rejected = !sense.malformed && sense.Rejected() && sense.asc==0x24;
        message << LiteOnReadback::CommandFailure(sense);
    }
    m_jitter.detail=message.str();
    return false;
}

// Only the host plan advances the cursor. Position is corroboration, never
// a seek target. The trial locks the provisional binary MSF time origin.
bool ScsiDrive::JitterPacket(DWORD at, DWORD count, JitterSample& sample,
                            const std::function<bool()>& current) {
    const bool addressed=m_jitter.format==JitterFormat::Addressed80;
    const DWORD address=addressed && !at && count>1 ? 1 : at;
    if (addressed && !address) {
        m_jitter.detail="DF 1B 80 readback skipped. No nonzero address in the requested interval.";
        return false;
    }
    if (!LiteOnReadback::PositionedPacket(m_jitter,sample,at,count,address,
            JitterFormatName(m_jitter.format),[&] {
                bool rejected=false;
                return JitterReady(current) &&
                    JitterCommand(addressed ? 0x80 : 0xa2,address,sample,rejected) && JitterReady(current);
            })) return false;
    const auto& p=sample.packet;
    sample.jitter=(int(p[4])<<8)|p[5];
    const int beta=(int(p[6])<<8)|p[7];
    sample.beta=beta>=32768 ? beta-65536 : beta;
    return true;
}

bool ScsiDrive::SupportsLiteOnJitter(DWORD first, DWORD last, const std::function<bool()>& current) {
    if (m_jitter.active || m_feTe.active || m_liteonScanActive) {
        m_jitter.detail="A drive scan is already active.";
        return false;
    }
    m_jitter={};
    m_jitter.session=OpenSession();
    if (first>last || last>=449850 || !JitterReady(current)) return false;
    if (!SupportsLiteOnScan(first,last,m_balanceReads,current)) {
        m_jitter.detail="LiteOn quality probe unavailable. No jitter command was tested.";
        return false;
    }
    // An independent warm-up is never counted as a measurement. Re-seek to
    // the first sector before scanning so early defects remain in the report.
    const DWORD trial = first+(std::min)(last-first,75UL);
    if (!JitterReady(current)) return false;
    if (!SeekToLBA(trial)) {
        m_jitter.detail="Could not seek to the audio probe at LBA "+std::to_string(trial)+".";
        if (m_lastSeekSenseKey && m_lastSeekSenseKey!=0xff)
            m_jitter.detail+=SenseText(m_lastSeekSenseKey,m_lastSeekASC,m_lastSeekASCQ);
        return false;
    }
    if (!JitterReady(current)) return false;
    JitterSample packet;
    bool rejected=false;
    std::string firstFailure;
    if (JitterCommand(0xa1,trial,packet,rejected)) {
        m_jitter.format=JitterFormat::LegacyA2;
        std::this_thread::sleep_for(std::chrono::milliseconds(200));
    } else {
        if (!rejected || !JitterReady(current)) return false;
        firstFailure=m_jitter.detail+"\n  ";
        m_jitter.format=JitterFormat::Addressed80;
    }
    if (!JitterReady(current)) {
        m_jitter.format=JitterFormat::Unknown;
        return false;
    }
    if (!LiteOnScanDriveHead(trial,1,current)) {
        m_jitter.format=JitterFormat::Unknown;
        m_jitter.detail=firstFailure+"Could not read the audio probe sector at LBA "+std::to_string(trial)+".";
        return false;
    }
    if (!JitterPacket(trial,1,packet,current)) {
        m_jitter.format=JitterFormat::Unknown;
        m_jitter.detail=firstFailure+m_jitter.detail;
        return false;
    }
    m_jitter.trial=packet;
    m_jitter.detail.clear();
    return true;
}

bool ScsiDrive::LiteOnJitterStart(DWORD first, DWORD last, const std::function<bool()>& current) {
    if (m_jitter.active) {
        LiteOnJitterStop();
        m_jitter.detail="Previous jitter interval was still active.";
        return false;
    }
    if (m_feTe.active || m_liteonScanActive || first>last || last>=449850 ||
        m_jitter.format==JitterFormat::Unknown || !JitterReady(current)) return false;
    m_jitter.detail.clear();
    if (!SeekToLBA(first)) {
        m_jitter.detail="Could not seek to scan start LBA "+std::to_string(first)+".";
        if (m_lastSeekSenseKey && m_lastSeekSenseKey!=0xff)
            m_jitter.detail+=SenseText(m_lastSeekSenseKey,m_lastSeekASC,m_lastSeekASCQ);
        return false;
    }
    if (!JitterReady(current)) return false;
    if (m_jitter.format==JitterFormat::LegacyA2) {
        bool rejected=false;
        JitterSample init;
        if (!JitterCommand(0xa1,first,init,rejected) || !JitterReady(current)) return false;
    }
    m_jitter.cursor=first;
    m_jitter.last=last;
    m_jitter.active=true;
    return true;
}

bool ScsiDrive::LiteOnJitterPoll(JitterSample& sample, bool& done, const std::function<bool()>& current) {
    sample={};
    done=false;
    if (!m_jitter.active) return false;
    const auto interval=CdScanInterval::At(m_jitter.cursor,m_jitter.last);
    if (!interval.sectors || !JitterReady(current)) {
        LiteOnJitterStop();
        return false;
    }
    const auto before=m_balanceReads ? m_balanceReads->faults.size() : 0;
    if (!LiteOnScanDriveHead(interval.startLba,interval.sectors,current)) {
        m_jitter.detail="Audio read failed at interval LBA "+std::to_string(interval.startLba)+
            ". Coverage is incomplete.";
        if (m_balanceReads) {
            for (size_t i=before; i<m_balanceReads->faults.size(); ++i) {
                const auto& f=m_balanceReads->faults[i];
                m_jitter.detail+=" READ CD at LBA "+std::to_string(f.at)+
                    (f.shortTransfer ? " short transfer" : SenseText(f.key,f.asc,f.ascq))+".";
            }
        }
        LiteOnJitterStop();
        return false;
    }
    if (!JitterPacket(interval.startLba,interval.sectors,sample,current)) {
        LiteOnJitterStop();
        return false;
    }
    done=interval.final;
    if (done) LiteOnJitterStop();
    else m_jitter.cursor+=interval.sectors;
    return true;
}

void ScsiDrive::LiteOnJitterStop() {
    // No explicit stop command is documented for these reads.
    m_jitter.active=false;
    m_jitter.cursor=m_jitter.last=0;
}
